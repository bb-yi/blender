#include "pt_ray_backend.slangh"
#include "pt_trace_core.slangh"

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID)
{
  uint2 res = pt.resolution;
  uint2 grid = (res + 3u) >> 2u;
  if (gid.x >= grid.x || gid.y >= grid.y) {
    return;
  }
  pt_sharc_train_pixel(gid.xy, res);
}
