struct PtPayload { uint dummy; };

[shader("closesthit")]
void main(inout PtPayload payload, in BuiltInTriangleIntersectionAttributes attr) {}
