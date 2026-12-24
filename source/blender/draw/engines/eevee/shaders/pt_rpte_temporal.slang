#include "pt_ray_backend.slangh"
#include "pt_trace_core.slangh"

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID)
{
  pt_rpte_temporal_main(gid.xy);
}
