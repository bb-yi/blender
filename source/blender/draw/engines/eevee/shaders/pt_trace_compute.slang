#include "pt_ray_backend.slangh"
#include "pt_trace_core.slangh"

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID)
{
  uint2 px = gid.xy;
  uint2 res = pt.resolution;
  if (px.x >= res.x || px.y >= res.y) {
    return;
  }
  pt_trace_pixel(px, res);
}
