#include "pt_ray_backend.slangh"
#include "pt_trace_core.slangh"

[shader("raygeneration")]
void main()
{
  uint2 px = DispatchRaysIndex().xy;
  uint2 res = DispatchRaysDimensions().xy;
  if (px.x >= res.x || px.y >= res.y) {
    return;
  }
  pt_trace_pixel(px, res);
}
