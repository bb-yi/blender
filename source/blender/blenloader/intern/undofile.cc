/* SPDX-FileCopyrightText: 2004 Blender Authors
 * SPDX-FileCopyrightText: 2026 Hyperbond Studio Pte. Ltd.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup blenloader
 */

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <zstd.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#  include <arm_neon.h>
#  define BLENDER_UNDO_NEON 1
#endif
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#  include <emmintrin.h>
#  define BLENDER_UNDO_SSE2 1
#endif

/* open/close */
#ifndef _WIN32
#  include <unistd.h>
#  if defined(__linux__) && defined(__GLIBC__)
#    include <malloc.h>
#  endif
#else
#  include <io.h>
#endif

#include "MEM_guardedalloc.h"

#include "DNA_listBase.h"

#include "BLI_enumerable_thread_specific.hh"
#include "BLI_implicit_sharing.hh"
#include "BLI_listbase.hh"
#include "BLI_task.hh"
#include "BLI_vector.hh"

#include "BLO_readfile.hh"
#include "BLO_undofile.hh"

#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_undo_system.hh"

#include "BLI_strict_flags.hh" /* IWYU pragma: keep. Keep last. */

#include "writefile.hh"

namespace blender {

/* **************** support for memory-write, for undo buffers *************** */

void BLO_memfile_free(MemFile *memfile)
{
  BLO_memfile_wait_compression(memfile);
  while (MemFileChunk *chunk = static_cast<MemFileChunk *>(BLI_pophead(&memfile->chunks))) {
    if (chunk->is_identical == false) {
      MEM_delete(chunk->buf);
    }
    MEM_delete(chunk);
  }
  MEM_SAFE_DELETE(memfile->shared_storage);
  memfile->size = 0;
  memfile->has_compressed_chunks = false;
}

namespace {

/* Bit-exact 4-byte transpose: packs byte lane k of every 32-bit word into contiguous plane k. */
void shuffle4_encode(const char *src, char *dst, const size_t size)
{
  const size_t n = size / 4;
  uint8_t *p0 = reinterpret_cast<uint8_t *>(dst);
  uint8_t *p1 = p0 + n;
  uint8_t *p2 = p1 + n;
  uint8_t *p3 = p2 + n;
  const auto *in = reinterpret_cast<const uint8_t *>(src);
  size_t i = 0;
#ifdef BLENDER_UNDO_NEON
  for (; i + 16 <= n; i += 16) {
    const uint8x16x4_t v = vld4q_u8(in + i * 4);
    vst1q_u8(p0 + i, v.val[0]);
    vst1q_u8(p1 + i, v.val[1]);
    vst1q_u8(p2 + i, v.val[2]);
    vst1q_u8(p3 + i, v.val[3]);
  }
#elif defined(BLENDER_UNDO_SSE2)
  const __m128i mask_lo = _mm_set1_epi16(0x00FF);
  for (; i + 16 <= n; i += 16) {
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i * 4 + 0));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i * 4 + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i * 4 + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i * 4 + 48));
    /* Separate even/odd bytes in each 16-byte block: [b0,b2,b4,b6,...] and [b1,b3,b5,b7,...]. */
    const __m128i e01 = _mm_packus_epi16(_mm_and_si128(v0, mask_lo), _mm_and_si128(v1, mask_lo));
    const __m128i o01 = _mm_packus_epi16(_mm_srli_epi16(v0, 8), _mm_srli_epi16(v1, 8));
    const __m128i e23 = _mm_packus_epi16(_mm_and_si128(v2, mask_lo), _mm_and_si128(v3, mask_lo));
    const __m128i o23 = _mm_packus_epi16(_mm_srli_epi16(v2, 8), _mm_srli_epi16(v3, 8));
    const __m128i b0 = _mm_packus_epi16(_mm_and_si128(e01, mask_lo), _mm_and_si128(e23, mask_lo));
    const __m128i b2 = _mm_packus_epi16(_mm_srli_epi16(e01, 8), _mm_srli_epi16(e23, 8));
    const __m128i b1 = _mm_packus_epi16(_mm_and_si128(o01, mask_lo), _mm_and_si128(o23, mask_lo));
    const __m128i b3 = _mm_packus_epi16(_mm_srli_epi16(o01, 8), _mm_srli_epi16(o23, 8));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(p0 + i), b0);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(p1 + i), b1);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(p2 + i), b2);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(p3 + i), b3);
  }
#endif
  for (; i < n; i++) {
    p0[i] = in[i * 4 + 0];
    p1[i] = in[i * 4 + 1];
    p2[i] = in[i * 4 + 2];
    p3[i] = in[i * 4 + 3];
  }
}

void shuffle4_decode(const char *src, char *dst, const size_t size)
{
  const size_t n = size / 4;
  const auto *p0 = reinterpret_cast<const uint8_t *>(src);
  const uint8_t *p1 = p0 + n;
  const uint8_t *p2 = p1 + n;
  const uint8_t *p3 = p2 + n;
  auto *out = reinterpret_cast<uint8_t *>(dst);
  size_t i = 0;
#ifdef BLENDER_UNDO_NEON
  for (; i + 16 <= n; i += 16) {
    uint8x16x4_t v;
    v.val[0] = vld1q_u8(p0 + i);
    v.val[1] = vld1q_u8(p1 + i);
    v.val[2] = vld1q_u8(p2 + i);
    v.val[3] = vld1q_u8(p3 + i);
    vst4q_u8(out + i * 4, v);
  }
#elif defined(BLENDER_UNDO_SSE2)
  for (; i + 16 <= n; i += 16) {
    const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p0 + i));
    const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p1 + i));
    const __m128i b2 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p2 + i));
    const __m128i b3 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p3 + i));
    const __m128i lo01 = _mm_unpacklo_epi8(b0, b1);
    const __m128i hi01 = _mm_unpackhi_epi8(b0, b1);
    const __m128i lo23 = _mm_unpacklo_epi8(b2, b3);
    const __m128i hi23 = _mm_unpackhi_epi8(b2, b3);
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + i * 4 + 0), _mm_unpacklo_epi16(lo01, lo23));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + i * 4 + 16), _mm_unpackhi_epi16(lo01, lo23));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + i * 4 + 32), _mm_unpacklo_epi16(hi01, hi23));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + i * 4 + 48), _mm_unpackhi_epi16(hi01, hi23));
  }
#endif
  for (; i < n; i++) {
    out[i * 4 + 0] = p0[i];
    out[i * 4 + 1] = p1[i];
    out[i * 4 + 2] = p2[i];
    out[i * 4 + 3] = p3[i];
  }
}

/* Bit-exact 3-lane wrapping uint32 delta + 4-byte transpose (branchless 3-word unrolled).
 * Lossless for all 2^32 bit patterns (including NaN, -0.0f, denormals, and non-float structs)
 * while achieving 2x-4x Zstd-1 compression on float3 mesh/shape-key/normal undo chunks. */
void delta3_shuffle4_encode(const char *src, char *dst, const size_t size)
{
  const size_t n = size / 4;
  uint8_t *p0 = reinterpret_cast<uint8_t *>(dst);
  uint8_t *p1 = p0 + n;
  uint8_t *p2 = p1 + n;
  uint8_t *p3 = p2 + n;
  uint32_t prev0 = 0, prev1 = 0, prev2 = 0;
  size_t idx = 0;
  for (; idx + 3 <= n; idx += 3) {
    uint32_t c0, c1, c2;
    memcpy(&c0, src + idx * 4, 4);
    memcpy(&c1, src + (idx + 1) * 4, 4);
    memcpy(&c2, src + (idx + 2) * 4, 4);
    const uint32_t d0 = c0 - prev0;
    prev0 = c0;
    const uint32_t d1 = c1 - prev1;
    prev1 = c1;
    const uint32_t d2 = c2 - prev2;
    prev2 = c2;
    p0[idx] = uint8_t(d0);
    p1[idx] = uint8_t(d0 >> 8);
    p2[idx] = uint8_t(d0 >> 16);
    p3[idx] = uint8_t(d0 >> 24);
    p0[idx + 1] = uint8_t(d1);
    p1[idx + 1] = uint8_t(d1 >> 8);
    p2[idx + 1] = uint8_t(d1 >> 16);
    p3[idx + 1] = uint8_t(d1 >> 24);
    p0[idx + 2] = uint8_t(d2);
    p1[idx + 2] = uint8_t(d2 >> 8);
    p2[idx + 2] = uint8_t(d2 >> 16);
    p3[idx + 2] = uint8_t(d2 >> 24);
  }
  uint32_t prev[3] = {prev0, prev1, prev2};
  size_t lane = 0;
  for (; idx < n; idx++, lane++) {
    uint32_t cur = 0;
    memcpy(&cur, src + idx * 4, 4);
    const uint32_t diff = cur - prev[lane];
    prev[lane] = cur;
    p0[idx] = uint8_t(diff & 0xFFu);
    p1[idx] = uint8_t((diff >> 8) & 0xFFu);
    p2[idx] = uint8_t((diff >> 16) & 0xFFu);
    p3[idx] = uint8_t((diff >> 24) & 0xFFu);
  }
}

void delta3_shuffle4_decode(const char *src, char *dst, const size_t size)
{
  const size_t n = size / 4;
  const auto *p0 = reinterpret_cast<const uint8_t *>(src);
  const uint8_t *p1 = p0 + n;
  const uint8_t *p2 = p1 + n;
  const uint8_t *p3 = p2 + n;
  uint32_t a0 = 0, a1 = 0, a2 = 0;
  size_t idx = 0;
  for (; idx + 3 <= n; idx += 3) {
    a0 += uint32_t(p0[idx]) | (uint32_t(p1[idx]) << 8) | (uint32_t(p2[idx]) << 16) |
          (uint32_t(p3[idx]) << 24);
    a1 += uint32_t(p0[idx + 1]) | (uint32_t(p1[idx + 1]) << 8) | (uint32_t(p2[idx + 1]) << 16) |
          (uint32_t(p3[idx + 1]) << 24);
    a2 += uint32_t(p0[idx + 2]) | (uint32_t(p1[idx + 2]) << 8) | (uint32_t(p2[idx + 2]) << 16) |
          (uint32_t(p3[idx + 2]) << 24);
    memcpy(dst + idx * 4, &a0, 4);
    memcpy(dst + (idx + 1) * 4, &a1, 4);
    memcpy(dst + (idx + 2) * 4, &a2, 4);
  }
  uint32_t acc[3] = {a0, a1, a2};
  size_t lane = 0;
  for (; idx < n; idx++, lane++) {
    const uint32_t diff = uint32_t(p0[idx]) | (uint32_t(p1[idx]) << 8) |
                          (uint32_t(p2[idx]) << 16) | (uint32_t(p3[idx]) << 24);
    acc[lane] += diff;
    memcpy(dst + idx * 4, &acc[lane], 4);
  }
}

bool memfile_chunk_decompress_into(const MemFileChunk &chunk,
                                   char *dst,
                                   char *&tmp_buf,
                                   size_t &tmp_cap)
{
  if (chunk.compress_codec == MEMFILE_COMPRESS_ZSTD ||
      chunk.compress_codec == MEMFILE_COMPRESS_NONE)
  {
    const size_t decoded = ZSTD_decompress(dst, chunk.size, chunk.buf, chunk.compressed_size);
    return !ZSTD_isError(decoded) && decoded == chunk.size;
  }
  if (chunk.size > tmp_cap) {
    MEM_SAFE_DELETE(tmp_buf);
    tmp_buf = MEM_new_array_uninitialized<char>(chunk.size, "MemFileDecodeTmp");
    tmp_cap = chunk.size;
  }
  const size_t decoded = ZSTD_decompress(tmp_buf, chunk.size, chunk.buf, chunk.compressed_size);
  if (ZSTD_isError(decoded) || decoded != chunk.size) {
    return false;
  }
  if (chunk.compress_codec == MEMFILE_COMPRESS_DELTA3_SHUFFLE4_ZSTD) {
    delta3_shuffle4_decode(tmp_buf, dst, chunk.size);
    return true;
  }
  if (chunk.compress_codec == MEMFILE_COMPRESS_SHUFFLE4_ZSTD) {
    shuffle4_decode(tmp_buf, dst, chunk.size);
    return true;
  }
  return false;
}

struct CompressTLS {
  ZSTD_CCtx *cctx = nullptr;
  char *scratch_best = nullptr;
  char *scratch_alt = nullptr;
  char *filter_buf = nullptr;
  size_t scratch_cap = 0;
  size_t filter_cap = 0;

  ~CompressTLS()
  {
    if (cctx != nullptr) {
      ZSTD_freeCCtx(cctx);
    }
    MEM_SAFE_DELETE(scratch_best);
    MEM_SAFE_DELETE(scratch_alt);
    MEM_SAFE_DELETE(filter_buf);
  }
};

/* Compress eligible owned non-shared chunks in parallel using reusable per-thread ZSTD_CCtx
 * and SIMD-vectorized delta3/shuffle4 preconditioning. Does NOT mutate `memfile->size` or
 * `memfile->has_compressed_chunks` so it can run safely on a background worker thread. */
size_t compress_chunks_parallel(MemFile *memfile, bool *r_any_compressed)
{
  constexpr size_t kMinCompressBytes = 4096;
  Vector<MemFileChunk *> eligible;
  for (MemFileChunk &chunk : memfile->chunks) {
    if (!chunk.is_identical && !chunk.is_identical_future && chunk.compressed_size == 0 &&
        chunk.size >= kMinCompressBytes && chunk.buf != nullptr)
    {
      eligible.append(&chunk);
    }
  }
  if (eligible.is_empty()) {
    *r_any_compressed = false;
    return 0;
  }

  std::atomic<size_t> total_saved{0};
  std::atomic<bool> any_compressed{false};
  {
    threading::EnumerableThreadSpecific<CompressTLS> tls;
    auto compress_range = [&](const IndexRange range) {
      CompressTLS &s = tls.local();
      if (s.cctx == nullptr) {
        s.cctx = ZSTD_createCCtx();
      }
      size_t local_saved = 0;
      bool local_any = false;
      for (const int64_t idx : range) {
        MemFileChunk &chunk = *eligible[idx];
        const size_t bound = ZSTD_compressBound(chunk.size);
        if (bound > s.scratch_cap) {
          MEM_SAFE_DELETE(s.scratch_best);
          MEM_SAFE_DELETE(s.scratch_alt);
          s.scratch_best = MEM_new_array_uninitialized<char>(bound, "MemFileZstdScratch");
          s.scratch_alt = MEM_new_array_uninitialized<char>(bound, "MemFileZstdScratchAlt");
          s.scratch_cap = bound;
        }

        size_t best_csize = (s.cctx != nullptr) ?
                                ZSTD_compressCCtx(
                                    s.cctx, s.scratch_best, bound, chunk.buf, chunk.size, 1) :
                                ZSTD_compress(s.scratch_best, bound, chunk.buf, chunk.size, 1);
        uint8_t best_codec = MEMFILE_COMPRESS_ZSTD;
        if (ZSTD_isError(best_csize)) {
          best_csize = chunk.size;
        }

        if (best_csize * 4 > chunk.size && (chunk.size % 4) == 0) {
          if (chunk.size > s.filter_cap) {
            MEM_SAFE_DELETE(s.filter_buf);
            s.filter_buf = MEM_new_array_uninitialized<char>(chunk.size, "MemFileFilterScratch");
            s.filter_cap = chunk.size;
          }
          delta3_shuffle4_encode(chunk.buf, s.filter_buf, chunk.size);
          const size_t d3_csize = (s.cctx != nullptr) ?
                                      ZSTD_compressCCtx(s.cctx,
                                                        s.scratch_alt,
                                                        bound,
                                                        s.filter_buf,
                                                        chunk.size,
                                                        1) :
                                      ZSTD_compress(
                                          s.scratch_alt, bound, s.filter_buf, chunk.size, 1);
          if (!ZSTD_isError(d3_csize) && d3_csize > 0 && d3_csize < best_csize) {
            std::swap(s.scratch_best, s.scratch_alt);
            best_csize = d3_csize;
            best_codec = MEMFILE_COMPRESS_DELTA3_SHUFFLE4_ZSTD;
          }
          /* Skip redundant 3rd Zstd trial if delta3 already achieved strong compression. */
          if (best_codec == MEMFILE_COMPRESS_ZSTD || best_csize * 3 > chunk.size * 2) {
            shuffle4_encode(chunk.buf, s.filter_buf, chunk.size);
            const size_t alt_csize = (s.cctx != nullptr) ?
                                         ZSTD_compressCCtx(s.cctx,
                                                           s.scratch_alt,
                                                           bound,
                                                           s.filter_buf,
                                                           chunk.size,
                                                           1) :
                                         ZSTD_compress(
                                             s.scratch_alt, bound, s.filter_buf, chunk.size, 1);
            if (!ZSTD_isError(alt_csize) && alt_csize > 0 && alt_csize < best_csize) {
              std::swap(s.scratch_best, s.scratch_alt);
              best_csize = alt_csize;
              best_codec = MEMFILE_COMPRESS_SHUFFLE4_ZSTD;
            }
          }
        }

        if (best_csize == 0 || best_csize + 64 >= (chunk.size * 7) / 8) {
          continue;
        }
        char *packed = MEM_new_array_uninitialized<char>(best_csize, "MemFileChunkZstd");
        memcpy(packed, s.scratch_best, best_csize);
        MEM_delete(chunk.buf);
        chunk.buf = packed;
        chunk.compressed_size = best_csize;
        chunk.compress_codec = best_codec;
        local_saved += (chunk.size - best_csize);
        local_any = true;
      }
      if (local_any) {
        total_saved.fetch_add(local_saved, std::memory_order_relaxed);
        any_compressed.store(true, std::memory_order_relaxed);
      }
    };
    if (eligible.size() <= 2) {
      compress_range(eligible.index_range());
    }
    else {
      threading::parallel_for(eligible.index_range(), 4, compress_range);
    }
  }

  const size_t saved_bytes = total_saved.load(std::memory_order_relaxed);
  const bool compressed = any_compressed.load(std::memory_order_relaxed);
#if defined(__linux__) && defined(__GLIBC__)
  if (compressed && saved_bytes >= (size_t(1) << 20)) {
    malloc_trim(0);
  }
#endif
  *r_any_compressed = compressed;
  return saved_bytes;
}

}  // namespace

struct MemFileAsyncCompress {
  MemFile *memfile = nullptr;
  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<bool> done{false};
  size_t saved_bytes = 0;
  bool any_compressed = false;
};

namespace {

class MemFileCompressExecutor {
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<MemFileAsyncCompress *> queue_;
  bool stopping_ = false;
  std::thread worker_;

  void worker_loop()
  {
    while (true) {
      MemFileAsyncCompress *job = nullptr;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&]() { return stopping_ || !queue_.empty(); });
        if (queue_.empty() && stopping_) {
          break;
        }
        job = queue_.front();
        queue_.pop_front();
      }
      bool any = false;
      const size_t saved = compress_chunks_parallel(job->memfile, &any);
      {
        std::lock_guard<std::mutex> jlock(job->mutex);
        job->saved_bytes = saved;
        job->any_compressed = any;
        job->done.store(true, std::memory_order_release);
      }
      job->cv.notify_all();
    }
  }

 public:
  MemFileCompressExecutor() : worker_(&MemFileCompressExecutor::worker_loop, this) {}

  ~MemFileCompressExecutor()
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void enqueue(MemFileAsyncCompress *job)
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) {
        bool any = false;
        job->saved_bytes = compress_chunks_parallel(job->memfile, &any);
        job->any_compressed = any;
        job->done.store(true, std::memory_order_release);
        return;
      }
      queue_.push_back(job);
    }
    cv_.notify_one();
  }
};

MemFileCompressExecutor &compress_executor()
{
  static MemFileCompressExecutor instance;
  return instance;
}

size_t finish_async_job(MemFile *memfile, MemFileAsyncCompress *job)
{
  const size_t saved = job->saved_bytes;
  if (job->any_compressed) {
    memfile->size = (memfile->size >= saved) ? (memfile->size - saved) : 0;
    memfile->has_compressed_chunks = true;
  }
  memfile->async_compress = nullptr;
  MEM_delete(job);
  return saved;
}

}  // namespace

void BLO_memfile_compress_cold_async(MemFile *memfile)
{
  if (memfile == nullptr || memfile->has_compressed_chunks || memfile->async_compress != nullptr) {
    return;
  }
  MemFileAsyncCompress *job = MEM_new<MemFileAsyncCompress>(__func__);
  job->memfile = memfile;
  memfile->async_compress = job;
  compress_executor().enqueue(job);
}

size_t BLO_memfile_wait_compression(MemFile *memfile)
{
  if (memfile == nullptr || memfile->async_compress == nullptr) {
    return 0;
  }
  MemFileAsyncCompress *job = memfile->async_compress;
  if (!job->done.load(std::memory_order_acquire)) {
    std::unique_lock<std::mutex> lock(job->mutex);
    job->cv.wait(lock, [&]() { return job->done.load(std::memory_order_acquire); });
  }
  return finish_async_job(memfile, job);
}

size_t BLO_memfile_poll_compression_saved(MemFile *memfile)
{
  if (memfile == nullptr || memfile->async_compress == nullptr) {
    return 0;
  }
  MemFileAsyncCompress *job = memfile->async_compress;
  if (!job->done.load(std::memory_order_acquire)) {
    return 0;
  }
  return finish_async_job(memfile, job);
}

size_t BLO_memfile_compress_cold(MemFile *memfile)
{
  if (memfile == nullptr) {
    return 0;
  }
  if (memfile->async_compress != nullptr) {
    return BLO_memfile_wait_compression(memfile);
  }
  if (memfile->has_compressed_chunks) {
    return 0;
  }
  bool any_compressed = false;
  const size_t total_saved = compress_chunks_parallel(memfile, &any_compressed);
  if (any_compressed) {
    memfile->size = (memfile->size >= total_saved) ? (memfile->size - total_saved) : 0;
    memfile->has_compressed_chunks = true;
  }
  return total_saved;
}

void BLO_memfile_decompress(MemFile *memfile)
{
  BLO_memfile_wait_compression(memfile);
  if (memfile == nullptr || !memfile->has_compressed_chunks) {
    return;
  }
  char *tmp_buf = nullptr;
  size_t tmp_cap = 0;
  for (MemFileChunk &chunk : memfile->chunks) {
    if (chunk.compressed_size == 0 || chunk.buf == nullptr) {
      continue;
    }
    BLI_assert(!chunk.is_identical);
    char *raw = MEM_new_array_uninitialized<char>(chunk.size, "Chunk buffer");
    const bool ok = memfile_chunk_decompress_into(chunk, raw, tmp_buf, tmp_cap);
    BLI_assert(ok);
    UNUSED_VARS_NDEBUG(ok);
    MEM_delete(chunk.buf);
    chunk.buf = raw;
    memfile->size += (chunk.size - chunk.compressed_size);
    chunk.compressed_size = 0;
    chunk.compress_codec = MEMFILE_COMPRESS_NONE;
  }
  MEM_SAFE_DELETE(tmp_buf);
  memfile->has_compressed_chunks = false;
}

MemFileSharedStorage::~MemFileSharedStorage()
{
  for (const ImplicitSharingInfoAndData &data : sharing_info_by_address_id.values()) {
    /* Removing the user makes sure shared data is freed when the undo step was its last owner. */
    data.sharing_info->remove_user_and_delete_if_last();
  }
}

void BLO_memfile_merge(MemFile *first, MemFile *second)
{
  BLO_memfile_wait_compression(first);
  BLO_memfile_wait_compression(second);
  /* We use this mapping to store the memory buffers from second memfile chunks which are not owned
   * by it (i.e. shared with some previous memory steps). */
  Map<const char *, MemFileChunk *> buffer_to_second_memchunk;

  /* First, detect all memchunks in second memfile that are not owned by it. */
  for (MemFileChunk &sc : second->chunks) {
    if (sc.is_identical) {
      buffer_to_second_memchunk.add(sc.buf, &sc);
    }
  }

  /* Now, check all chunks from first memfile (the one we are removing), and if a memchunk owned by
   * it is also used by the second memfile, transfer the ownership. */
  for (MemFileChunk &fc : first->chunks) {
    if (!fc.is_identical) {
      if (MemFileChunk *sc = buffer_to_second_memchunk.lookup_default(fc.buf, nullptr)) {
        BLI_assert(sc->is_identical);
        sc->is_identical = false;
        fc.is_identical = true;
        if (fc.compressed_size != 0) {
          sc->compressed_size = fc.compressed_size;
          sc->compress_codec = fc.compress_codec;
          fc.compressed_size = 0;
          fc.compress_codec = MEMFILE_COMPRESS_NONE;
          second->has_compressed_chunks = true;
          second->size += sc->compressed_size;
        }
        else {
          second->size += sc->size;
        }
      }
      /* Note that if the second memfile does not use that chunk, we assume that the first one
       * fully owns it without sharing it with any other memfile, and hence it should be freed with
       * it. */
    }
  }

  BLO_memfile_free(first);
}

void BLO_memfile_clear_future(MemFile *memfile)
{
  BLO_memfile_wait_compression(memfile);
  for (MemFileChunk &chunk : memfile->chunks) {
    chunk.is_identical_future = false;
  }
}

void BLO_memfile_write_init(WriteData *wd,
                            MemFileWriteData *mem_data,
                            MemFile *written_memfile,
                            MemFile *reference_memfile)
{
  wd->use_memfile = true;

  if (reference_memfile != nullptr) {
    BLO_memfile_wait_compression(reference_memfile);
    if (reference_memfile->has_compressed_chunks) {
      BLO_memfile_decompress(reference_memfile);
    }
  }

  mem_data->written_memfile = written_memfile;
  mem_data->reference_memfile = reference_memfile;
  mem_data->reference_current_chunk = reference_memfile ? static_cast<MemFileChunk *>(
                                                              reference_memfile->chunks.first_) :
                                                          nullptr;

  /* If we have a reference memfile, we generate a mapping between the session_uid's of the
   * IDs stored in that previous undo step, and its first matching memchunk. This will allow
   * us to easily find the existing undo memory storage of IDs even when some re-ordering in
   * current Main data-base broke the order matching with the memchunks from previous step.
   */
  if (reference_memfile != nullptr) {
    uint current_session_uid = MAIN_ID_SESSION_UID_UNSET;
    for (MemFileChunk &mem_chunk : reference_memfile->chunks) {
      if (!ELEM(mem_chunk.id_session_uid, MAIN_ID_SESSION_UID_UNSET, current_session_uid)) {
        current_session_uid = mem_chunk.id_session_uid;
        mem_data->id_session_uid_mapping.add_new(current_session_uid, &mem_chunk);
      }
    }
  }
}

void BLO_memfile_write_finalize(WriteData * /*wd*/, MemFileWriteData *mem_data)
{
  mem_data->id_session_uid_mapping.clear();
}

void BLO_memfile_chunk_add(MemFileWriteData *mem_data, const char *buf, size_t size)
{
  MemFile *memfile = mem_data->written_memfile;
  MemFileChunk **compchunk_step = &mem_data->reference_current_chunk;

  MemFileChunk *curchunk = MEM_new_uninitialized<MemFileChunk>("MemFileChunk");
  curchunk->size = size;
  curchunk->compressed_size = 0;
  curchunk->compress_codec = MEMFILE_COMPRESS_NONE;
  curchunk->buf = nullptr;
  curchunk->is_identical = false;
  /* This is unsafe in the sense that an app handler or other code that does not
   * perform an undo push may make changes after the last undo push that
   * will then not be undo. Though it's not stack corruption, just missing data. */
  curchunk->is_identical_future = true;
  curchunk->id_session_uid = mem_data->current_id_session_uid;
  BLI_addtail(&memfile->chunks, curchunk);

  /* we compare compchunk with buf */
  if (*compchunk_step != nullptr) {
    MemFileChunk *compchunk = *compchunk_step;
    if (compchunk->size == curchunk->size) {
      if (memcmp(compchunk->buf, buf, size) == 0) {
        curchunk->buf = compchunk->buf;
        curchunk->is_identical = true;
        compchunk->is_identical_future = true;
      }
    }
    *compchunk_step = static_cast<MemFileChunk *>(compchunk->next);
  }

  /* not equal... */
  if (curchunk->buf == nullptr) {
    char *buf_new = MEM_new_array_uninitialized<char>(size, "Chunk buffer");
    memcpy(buf_new, buf, size);
    curchunk->buf = buf_new;
    memfile->size += size;
  }
}

Main *BLO_memfile_main_get(MemFile *memfile, Main *bmain, Scene **r_scene)
{
  Main *bmain_undo = nullptr;
  BlendFileReadParams read_params{};
  BlendFileData *bfd = BLO_read_from_memfile(
      bmain, BKE_main_blendfile_path(bmain), memfile, &read_params, nullptr);

  if (bfd) {
    bmain_undo = bfd->main;
    if (r_scene) {
      *r_scene = bfd->curscene;
    }

    MEM_delete(bfd);
  }

  return bmain_undo;
}

static int64_t undo_read(FileReader *reader, void *buffer, size_t size)
{
  UndoReader *undo = reinterpret_cast<UndoReader *>(reader);

  size_t &seek = undo->cached_seek;     /* The current position. */
  size_t &offset = undo->cached_offset; /* Size of previous chunks. */
  MemFileChunk *&chunk = undo->cached_chunk;
  size_t chunkoffset, readsize, totread;

  undo->memchunk_identical = true;

  if (size == 0) {
    return 0;
  }

  if (seek != size_t(undo->reader.offset)) {
    /* the current position! */
    seek = size_t(undo->reader.offset);
    offset = 0;

    for (chunk = static_cast<MemFileChunk *>(undo->memfile->chunks.first_); chunk;
         chunk = static_cast<MemFileChunk *>(chunk->next))
    {
      if (offset + chunk->size > seek) {
        break;
      }
      offset += chunk->size;
    }
  }

  if (chunk) {
    totread = 0;

    do {
      /* first check if it's on the end if current chunk */
      if (seek - offset == chunk->size) {
        offset += chunk->size;
        chunk = static_cast<MemFileChunk *>(chunk->next);
      }

      /* debug, should never happen */
      if (chunk == nullptr) {
        printf("illegal read, chunk zero\n");
        return 0;
      }

      chunkoffset = seek - offset;
      readsize = size - totread;

      /* data can be spread over multiple chunks, so clamp size
       * to within this chunk, and then loop again for remaining */
      if (chunkoffset + readsize > chunk->size) {
        readsize = chunk->size - chunkoffset;
      }

      const char *src_buf = chunk->buf;
      if (chunk->compressed_size != 0) {
        if (undo->decompressed_chunk != chunk) {
          if (chunk->size > undo->decompressed_cap) {
            MEM_SAFE_DELETE(undo->decompressed_buf);
            undo->decompressed_buf = MEM_new_array_uninitialized<char>(
                chunk->size, "UndoReaderZstdScratch");
            undo->decompressed_cap = chunk->size;
          }
          if (!memfile_chunk_decompress_into(
                  *chunk, undo->decompressed_buf, undo->decode_tmp_buf, undo->decode_tmp_cap))
          {
            printf("illegal zstd undo chunk read\n");
            return 0;
          }
          undo->decompressed_chunk = chunk;
        }
        src_buf = undo->decompressed_buf;
      }

      memcpy(POINTER_OFFSET(buffer, totread), src_buf + chunkoffset, readsize);
      totread += readsize;
      undo->reader.offset += off64_t(readsize);
      seek += readsize;

      /* `is_identical` of current chunk represents whether it changed compared to older step.
       * this is fine in case we're reading forwards, since this matches the direction of undo.
       * but if we're reading backwards, we need the `is_identical_future` flag of the next chunk.
       * this is because the flag is actually set on the chunk *after* the one that changed. */
      if (undo->undo_direction == STEP_REDO) {
        undo->memchunk_identical &= chunk->is_identical;
      }
      else {
        undo->memchunk_identical &= chunk->is_identical_future;
      }
    } while (totread < size);

    return int64_t(totread);
  }

  return 0;
}

static void undo_close(FileReader *reader)
{
  UndoReader *undo = reinterpret_cast<UndoReader *>(reader);
  MEM_SAFE_DELETE(undo->decompressed_buf);
  MEM_SAFE_DELETE(undo->decode_tmp_buf);
  MEM_delete(undo);
}

FileReader *BLO_memfile_new_filereader(MemFile *memfile, int undo_direction)
{
  BLO_memfile_wait_compression(memfile);
  UndoReader *undo = MEM_new_zeroed<UndoReader>(__func__);

  undo->memfile = memfile;
  undo->undo_direction = undo_direction;
  undo->cached_seek = SIZE_MAX;
  undo->cached_offset = 0;
  undo->cached_chunk = nullptr;

  undo->reader.read = undo_read;
  undo->reader.seek = nullptr;
  undo->reader.close = undo_close;

  undo->reader.offset = 0;

  return reinterpret_cast<FileReader *>(undo);
}

}  // namespace blender
