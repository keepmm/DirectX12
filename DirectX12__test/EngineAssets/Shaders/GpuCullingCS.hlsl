// ==============================================================================
//  DirectX 12 GPU-Driven Culling Compute Shader (ExecuteIndirect)
//  GPU 上でカメラの視錐台6平面 (Frustum Planes) に対する境界球判定を行い、
//  画面内に存在するオブジェクトのみの DrawIndexedInstanced コマンドを生成する。
// ==============================================================================

struct GpuInstanceData
{
    float4x4 world;
    float4 boundingSphere; // xyz: 中心座標, w: 半径
    uint2 cbAddress;       // D3D12_GPU_VIRTUAL_ADDRESS (低位32bit, 高位32bit)
    uint pad0;
    uint pad1;
};

struct IndirectDrawCommand
{
    uint2 cbGpuAddress; // 64bit CBV アドレス (b1: ObjectCB)
    uint indexCountPerInstance;
    uint instanceCount;
    uint startIndexLocation;
    int baseVertexLocation;
    uint startInstanceLocation;
    uint pad; // 32バイトアライメント整合用
};

StructuredBuffer<GpuInstanceData> g_Instances : register(t0);
RWStructuredBuffer<IndirectDrawCommand> g_OutputCommands : register(u0);
RWByteAddressBuffer g_CountBuffer : register(u1);

cbuffer CullingCB : register(b0)
{
    float4 frustumPlanes[6]; // 視錐台の6面 (xyz: 法線, w: 距離)
    uint totalInstances;
    uint indexCountPerInstance;
    uint startIndexLocation;
    int baseVertexLocation;
    uint instanceOffset;    // インスタンスバッファ内の開始オフセット
    uint commandOffset;     // コマンドバッファ内の開始オフセット
    uint countByteOffset;   // カウントバッファ内のバイトオフセット
    uint pad;
};

[numthreads(64, 1, 1)]
void CullingCS(uint3 DTid : SV_DispatchThreadID)
{
    uint localId = DTid.x;
    if (localId >= totalInstances) return;

    uint globalInstId = instanceOffset + localId;
    GpuInstanceData inst = g_Instances[globalInstId];
    float3 center = inst.boundingSphere.xyz;
    float radius = inst.boundingSphere.w;

    // 視錐台カリング (6面すべてに対して球の外側判定)
    [unroll]
    for (int i = 0; i < 6; ++i)
    {
        float dist = dot(frustumPlanes[i].xyz, center) + frustumPlanes[i].w;
        if (dist < -radius)
        {
            // 視錐台外 → カリング破棄！
            return;
        }
    }

    // 生き残ったインスタンス：カウントを加算してコマンドバッファへ書き込み
    uint outIndex;
    g_CountBuffer.InterlockedAdd(countByteOffset, 1, outIndex);

    IndirectDrawCommand cmd;
    cmd.cbGpuAddress = inst.cbAddress;
    cmd.indexCountPerInstance = indexCountPerInstance;
    cmd.instanceCount = 1;
    cmd.startIndexLocation = startIndexLocation;
    cmd.baseVertexLocation = baseVertexLocation;
    cmd.startInstanceLocation = 0;
    cmd.pad = 0;

    g_OutputCommands[commandOffset + outIndex] = cmd;
}
