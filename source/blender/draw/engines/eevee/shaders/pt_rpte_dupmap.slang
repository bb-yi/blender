#include "pt_ray_backend.slangh"
#include "pt_trace_core.slangh"

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_DispatchThreadID, uint3 ltid : SV_GroupThreadID)
{
  pt_rpte_dupmap_main(gid.xy, ltid.xy);
}
