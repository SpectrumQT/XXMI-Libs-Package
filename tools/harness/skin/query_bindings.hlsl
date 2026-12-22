RaytracingAccelerationStructure primary : register(t0);
RaytracingAccelerationStructure alternatives[3] : register(t1, space3);
RWBuffer<float> hits : register(u0);
cbuffer Inputs : register(b0) { uint slot; uint mask; };

[numthreads(1, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    RayDesc ray = {float3(id, 0, 0), 0, float3(0, 0, 1), 10};
    RayQuery<RAY_FLAG_FORCE_OPAQUE> first;
    first.TraceRayInline(primary, 0, 255, ray);
    while (first.Proceed()) {}
    hits[2 * id] = first.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? first.CommittedRayT() : 0;

    RayQuery<RAY_FLAG_NONE> second;
    second.TraceRayInline(alternatives[slot], 0, mask, ray);
    while (second.Proceed()) {
        if (second.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE && second.CandidateTriangleBarycentrics().x > 0.4)
            second.CommitNonOpaqueTriangleHit();
    }
    hits[2 * id + 1] = second.CommittedStatus();
}
