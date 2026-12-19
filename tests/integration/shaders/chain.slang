// A list of arguments a pass both writes and is dispatched by, as a culling pass that goes through one list and fills another.

RWStructuredBuffer<uint> args;      // two dispatches' arguments, four uints each
RWStructuredBuffer<uint> ran;       // a uint a stage: how many groups of it ran

/** Dispatched by the first arguments, it writes the second: late, so that what does not wait for it reads them too soon. */
[shader("compute")]
[numthreads(1, 1, 1)]
void fill(uint3 group : SV_GroupID)
{
    uint x = args[0] + group.x;
    for (uint i = 0; i < 20000000; ++i) x = x * 1664525u + 1013904223u;
    InterlockedAdd(ran[0], 1);
    args[4] = x == 0 ? 2 : 3;       // 3, for any start a list has
    args[5] = 1;
    args[6] = 1;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void follow() { InterlockedAdd(ran[1], 1); }

// The same buffer read in two ways by one draw: where it takes its arguments, and in its fragments.
StructuredBuffer<uint> drawn;

[shader("vertex")]
float4 corner(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0); }

[shader("fragment")]
float4 counted() : SV_Target { return float4(0.0, drawn[0] == 3 ? 1.0 : 0.0, 0.0, 1.0); }
