/* SPDX-FileCopyrightText: 2004 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup blenloader
 * External write-file function prototypes.
 */

#include "BLI_filereader.hh"
#include "BLI_implicit_sharing.hh"
#include "BLI_map.hh"

#include "DNA_listBase.h"

namespace blender {

struct Main;
struct Scene;
struct WriteData;
struct WriteDataStableAddressIDs;
struct MemFileAsyncCompress;

enum {
  MEMFILE_COMPRESS_NONE = 0,
  MEMFILE_COMPRESS_ZSTD = 1,
  MEMFILE_COMPRESS_SHUFFLE4_ZSTD = 2,
  MEMFILE_COMPRESS_DELTA3_SHUFFLE4_ZSTD = 3,
};

struct MemFileSharedStorage {
  /**
   * Maps the address id to the shared data and corresponding sharing info..
   */
  Map<uint64_t, ImplicitSharingInfoAndData> sharing_info_by_address_id;

  ~MemFileSharedStorage();
};

struct MemFileChunk {
  void *next, *prev;
  const char *buf;
  /** Size in bytes (uncompressed logical size). */
  size_t size;
  /** Compressed byte size when > 0; `buf` holds the Zstd payload instead of raw bytes. */
  size_t compressed_size;
  /** Compression codec (`MEMFILE_COMPRESS_*`). */
  uint8_t compress_codec;
  /** When true, this chunk doesn't own the memory, it's shared with a previous #MemFileChunk */
  bool is_identical;
  /**
   * When true, this chunk is also identical to the one in the next step (used by undo code to
   * detect unchanged IDs).
   * Defined when writing the next step (i.e. last undo step has those always false).
   */
  bool is_identical_future;
  /**
   * Session UID of the ID being currently written (MAIN_ID_SESSION_UID_UNSET when not writing
   * ID-related data). Used to find matching chunks in previous memundo step.
   */
  uint id_session_uid;
};

struct MemFile {
  ListBaseT<MemFileChunk> chunks;
  size_t size;
  /**
   * Some data is not serialized into a new buffer because the undo-step can take ownership of it
   * without making a copy. This is faster and requires less memory.
   */
  MemFileSharedStorage *shared_storage;
  /** Optional in-flight background cold compression job (null when idle or completed). */
  MemFileAsyncCompress *async_compress;
  /** True when one or more owned, non-shared chunks in this memfile are Zstd-compressed. */
  bool has_compressed_chunks;
};

struct MemFileWriteData {
  MemFile *written_memfile;
  MemFile *reference_memfile;

  uint current_id_session_uid;
  MemFileChunk *reference_current_chunk;

  /** Maps an ID session uid to its first reference MemFileChunk, if existing. */
  Map<uint, MemFileChunk *> id_session_uid_mapping;
};

struct MemFileUndoData {
  char filepath[/*FILE_MAX*/ 1024];
  MemFile memfile;
  size_t undo_size;
};

/* FileReader-compatible wrapper for reading MemFiles */
struct UndoReader {
  FileReader reader;

  MemFile *memfile;
  int undo_direction;

  bool memchunk_identical;

  /** Per-reader cursor cache for sequential reads (re-entrant across readers). */
  size_t cached_seek;
  size_t cached_offset;
  MemFileChunk *cached_chunk;
  /** Reusable decompression scratch buffer for Zstd-compressed cold chunks. */
  char *decompressed_buf;
  size_t decompressed_cap;
  /** Secondary scratch buffer used when inverting byte-shuffled/delta-coded cold chunks. */
  char *decode_tmp_buf;
  size_t decode_tmp_cap;
  const MemFileChunk *decompressed_chunk;
};

/* Actually only used `writefile.cc`. */

void BLO_memfile_write_init(WriteData *wd,
                            MemFileWriteData *mem_data,
                            MemFile *written_memfile,
                            MemFile *reference_memfile);
void BLO_memfile_write_finalize(WriteData *wd, MemFileWriteData *mem_data);

void BLO_memfile_chunk_add(MemFileWriteData *mem_data, const char *buf, size_t size);

/* exports */

/**
 * Not memfile itself.
 */
/* **************** support for memory-write, for undo buffers *************** */

void BLO_memfile_free(MemFile *memfile);
/**
 * Result is that 'first' is being freed.
 * To keep the #MemFile linked list of consistent, `first` is always first in list.
 */
void BLO_memfile_merge(MemFile *first, MemFile *second);
/**
 * Clear is_identical_future before adding next memfile.
 */
void BLO_memfile_clear_future(MemFile *memfile);

/* Utilities. */

Main *BLO_memfile_main_get(MemFile *memfile, Main *bmain, Scene **r_scene);

FileReader *BLO_memfile_new_filereader(MemFile *memfile, int undo_direction);

/** Compress owned, non-shared-with-future cold chunks with Zstd level 1; returns bytes saved. */
size_t BLO_memfile_compress_cold(MemFile *memfile);

/** Dispatch cold chunk compression asynchronously on a background worker (non-blocking). */
void BLO_memfile_compress_cold_async(MemFile *memfile);

/** Wait for any in-flight async cold compression on `memfile` to finish and return bytes saved. */
size_t BLO_memfile_wait_compression(MemFile *memfile);

/** Non-blocking poll: if async cold compression finished, apply and return bytes saved. */
size_t BLO_memfile_poll_compression_saved(MemFile *memfile);

/** Decompress any Zstd-compressed chunks in `memfile` back to raw buffers in place. */
void BLO_memfile_decompress(MemFile *memfile);

}  // namespace blender
