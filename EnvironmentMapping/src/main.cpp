// =============================================================================
//  DirectX 12 環境マッピング (Environment Mapping) サンプル
//
//  - プロシージャル生成したキューブマップ (空 / 太陽 / ビル群 / 市松模様の地面)
//  - スカイボックス描画 (フルスクリーン三角形 + 逆ビュープロジェクション)
//  - 球とトーラスに対する 反射 / 屈折 / フレネル / 粗い金属 の環境マッピング
//
//  操作:
//    マウス左ドラッグ : カメラ回転        ホイール : ズーム
//    1 〜 4           : 描画モード切替    ↑ / ↓   : 屈折率
//    ← / →           : 粗さ (モード 4)   Space    : 回転の一時停止
//    Esc              : 終了
// =============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

// ビルド時に FXC でコンパイルされたシェーダーのバイトコード (vcxproj の FxCompile を参照)
#include "SkyboxVS.h"
#include "SkyboxPS.h"
#include "ObjectVS.h"
#include "ObjectPS.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
// -----------------------------------------------------------------------------
//  定数
// -----------------------------------------------------------------------------
constexpr UINT        kFrameCount       = 2;
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kRtvFormat        = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; // ガンマ補正は RTV に任せる
constexpr DXGI_FORMAT kDepthFormat      = DXGI_FORMAT_D32_FLOAT;
constexpr DXGI_FORMAT kCubeFormat       = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
constexpr UINT        kCubeSize         = 512;
constexpr UINT        kMaxDraws         = 16;
constexpr float       kPi               = 3.14159265358979f;

const wchar_t* const kModeNames[] = {
    L"1: 鏡面反射 (Reflection)",
    L"2: 屈折 (Refraction)",
    L"3: フレネル + 色収差 (Glass)",
    L"4: 粗い金属 (Rough Gold)",
};

void ThrowIfFailed(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        char buf[256];
        sprintf_s(buf, "%s が失敗しました (HRESULT = 0x%08X)", what, static_cast<unsigned>(hr));
        throw std::runtime_error(buf);
    }
}

// -----------------------------------------------------------------------------
//  シェーダーに渡す定数 (shaders/Common.hlsli の cbuffer と同じレイアウト)
//  ルート CBV のアドレスは 256 バイト境界が必要なので、サイズを 256 バイトに揃える。
// -----------------------------------------------------------------------------
struct DrawConstants
{
    XMFLOAT4X4 world;
    XMFLOAT4X4 viewProj;
    XMFLOAT4X4 invViewProj;
    XMFLOAT3   cameraPos;
    float      time;
    XMFLOAT4   baseColor; // rgb: 色味, a: 粗さ
    UINT       mode;
    float      eta;
    float      padding[2];
    float      reserved[4]; // 256 バイトに揃えるための詰め物
};
static_assert(sizeof(DrawConstants) == 256, "DrawConstants must be 256 bytes");

// -----------------------------------------------------------------------------
//  メッシュ生成
// -----------------------------------------------------------------------------
struct Vertex
{
    XMFLOAT3 position;
    XMFLOAT3 normal;
};

struct MeshData
{
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
};

// (a, c, b), (c, d, b) の順で並べると、D3D 既定 (時計回りが表) で外側が表になる
void AppendGridIndices(MeshData& mesh, UINT rows, UINT cols)
{
    for (UINT i = 0; i < rows; ++i)
    {
        for (UINT j = 0; j < cols; ++j)
        {
            const uint32_t a = i * (cols + 1) + j;
            const uint32_t b = a + cols + 1;
            const uint32_t c = a + 1;
            const uint32_t d = b + 1;
            mesh.indices.insert(mesh.indices.end(), { a, c, b, c, d, b });
        }
    }
}

MeshData CreateSphere(float radius, UINT slices, UINT stacks)
{
    MeshData mesh;
    for (UINT i = 0; i <= stacks; ++i)
    {
        const float phi = kPi * i / stacks;
        for (UINT j = 0; j <= slices; ++j)
        {
            const float theta = 2.0f * kPi * j / slices;
            const XMFLOAT3 n(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta));
            mesh.vertices.push_back({ XMFLOAT3(n.x * radius, n.y * radius, n.z * radius), n });
        }
    }
    AppendGridIndices(mesh, stacks, slices);
    return mesh;
}

MeshData CreateTorus(float majorRadius, float minorRadius, UINT segmentsU, UINT segmentsV)
{
    MeshData mesh;
    for (UINT i = 0; i <= segmentsU; ++i)
    {
        const float u = 2.0f * kPi * i / segmentsU;
        for (UINT j = 0; j <= segmentsV; ++j)
        {
            const float v = 2.0f * kPi * j / segmentsV;
            const XMFLOAT3 n(std::cos(v) * std::cos(u), std::sin(v), std::cos(v) * std::sin(u));
            const float ring = majorRadius + minorRadius * std::cos(v);
            mesh.vertices.push_back({ XMFLOAT3(ring * std::cos(u), minorRadius * std::sin(v), ring * std::sin(u)), n });
        }
    }
    AppendGridIndices(mesh, segmentsU, segmentsV);
    return mesh;
}

// -----------------------------------------------------------------------------
//  プロシージャル環境マップ
// -----------------------------------------------------------------------------
struct Color
{
    float r, g, b;
};

Color Lerp(const Color& a, const Color& b, float t)
{
    return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
}

float Hash01(uint32_t n)
{
    n = (n << 13u) ^ n;
    n = n * (n * n * 15731u + 789221u) + 1376312589u;
    return static_cast<float>(n & 0x7fffffffu) / static_cast<float>(0x7fffffff);
}

float Fract(float x) { return x - std::floor(x); }

// 方向ベクトル (正規化済み) に対する環境の色 (リニア空間) を返す
Color EnvironmentColor(float dx, float dy, float dz)
{
    const Color horizon = { 0.70f, 0.80f, 0.95f };
    const Color zenith  = { 0.10f, 0.28f, 0.75f };

    if (dy >= 0.0f)
    {
        // 空のグラデーション
        Color c = Lerp(horizon, zenith, std::sqrt(dy));

        // 太陽
        const float sx = 0.45f, sy = 0.40f, sz = 0.80f;
        const float sl = std::sqrt(sx * sx + sy * sy + sz * sz);
        const float cosSun = std::max(0.0f, (dx * sx + dy * sy + dz * sz) / sl);
        const float sun = std::pow(cosSun, 1500.0f) * 4.0f + std::pow(cosSun, 12.0f) * 0.35f;
        c.r += sun * 1.00f;
        c.g += sun * 0.90f;
        c.b += sun * 0.70f;

        // 地平線上のビル群 (方位角ごとにランダムな高さ、窓の明かり付き)
        const float azimuth = (std::atan2(dz, dx) + kPi) / (2.0f * kPi); // 0..1
        const float elevation = std::asin(std::min(dy, 1.0f));
        const float columns = 64.0f;
        const uint32_t building = static_cast<uint32_t>(azimuth * columns);
        const float h = Hash01(building * 7919u + 13u);
        const float height = 0.03f + 0.20f * h * h;
        if (elevation < height)
        {
            c = { 0.05f + 0.04f * h, 0.06f + 0.03f * h, 0.09f + 0.05f * h };
            const float wx = Fract(azimuth * columns * 5.0f);
            const float wyCoord = elevation * 90.0f;
            const float wy = Fract(wyCoord);
            const uint32_t windowId = static_cast<uint32_t>(azimuth * columns * 5.0f) * 131u + static_cast<uint32_t>(wyCoord) * 17u;
            if (wx > 0.25f && wx < 0.75f && wy > 0.30f && wy < 0.75f && Hash01(windowId) > 0.55f)
            {
                c = { 1.0f, 0.72f, 0.35f };
            }
        }
        return c;
    }

    // 地面 (y = -1 の平面) に市松模様
    const float t = 1.0f / -dy;
    const float px = dx * t, pz = dz * t;
    const bool checker = ((static_cast<int>(std::floor(px * 0.5f)) + static_cast<int>(std::floor(pz * 0.5f))) & 1) != 0;
    Color ground = checker ? Color{ 0.75f, 0.75f, 0.72f } : Color{ 0.45f, 0.08f, 0.06f };

    // 遠くほど地平線の色に霞ませる
    const float fog = 1.0f - std::exp(-t * 0.06f);
    return Lerp(ground, horizon, fog);
}

uint8_t LinearToSrgb8(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    const float s = (c <= 0.0031308f) ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<uint8_t>(s * 255.0f + 0.5f);
}

// D3D のキューブマップ面 (+X, -X, +Y, -Y, +Z, -Z) 上の座標 (s, t ∈ [-1, 1]) を方向へ変換
void CubeFaceDirection(UINT face, float s, float t, float& x, float& y, float& z)
{
    switch (face)
    {
    case 0: x =  1.0f; y = -t;    z = -s;    break; // +X
    case 1: x = -1.0f; y = -t;    z =  s;    break; // -X
    case 2: x =  s;    y =  1.0f; z =  t;    break; // +Y
    case 3: x =  s;    y = -1.0f; z = -t;    break; // -Y
    case 4: x =  s;    y = -t;    z =  1.0f; break; // +Z
    default: x = -s;   y = -t;    z = -1.0f; break; // -Z
    }
    const float len = std::sqrt(x * x + y * y + z * z);
    x /= len; y /= len; z /= len;
}

// 全 6 面 × 全ミップの RGBA8 (sRGB) データを生成する。
// 戻り値は [face][mip] の順で並ぶ。ミップはリニア空間で 2x2 ボックスフィルタ。
std::vector<std::vector<uint8_t>> GenerateCubeMap(UINT size, UINT mipLevels)
{
    std::vector<std::vector<uint8_t>> result;
    result.reserve(6 * mipLevels);

    for (UINT face = 0; face < 6; ++face)
    {
        // ミップ 0 をリニア float で生成
        std::vector<Color> level(size * size);
        for (UINT y = 0; y < size; ++y)
        {
            for (UINT x = 0; x < size; ++x)
            {
                const float s = 2.0f * (x + 0.5f) / size - 1.0f;
                const float t = 2.0f * (y + 0.5f) / size - 1.0f;
                float dx, dy, dz;
                CubeFaceDirection(face, s, t, dx, dy, dz);
                level[y * size + x] = EnvironmentColor(dx, dy, dz);
            }
        }

        UINT levelSize = size;
        for (UINT mip = 0; mip < mipLevels; ++mip)
        {
            if (mip > 0)
            {
                const UINT newSize = std::max(1u, levelSize / 2);
                std::vector<Color> next(newSize * newSize);
                for (UINT y = 0; y < newSize; ++y)
                {
                    for (UINT x = 0; x < newSize; ++x)
                    {
                        const UINT x0 = std::min(x * 2, levelSize - 1), x1 = std::min(x * 2 + 1, levelSize - 1);
                        const UINT y0 = std::min(y * 2, levelSize - 1), y1 = std::min(y * 2 + 1, levelSize - 1);
                        const Color& a = level[y0 * levelSize + x0];
                        const Color& b = level[y0 * levelSize + x1];
                        const Color& c = level[y1 * levelSize + x0];
                        const Color& d = level[y1 * levelSize + x1];
                        next[y * newSize + x] = { (a.r + b.r + c.r + d.r) * 0.25f,
                                                  (a.g + b.g + c.g + d.g) * 0.25f,
                                                  (a.b + b.b + c.b + d.b) * 0.25f };
                    }
                }
                level.swap(next);
                levelSize = newSize;
            }

            std::vector<uint8_t> bytes(levelSize * levelSize * 4);
            for (size_t i = 0; i < level.size(); ++i)
            {
                bytes[i * 4 + 0] = LinearToSrgb8(level[i].r);
                bytes[i * 4 + 1] = LinearToSrgb8(level[i].g);
                bytes[i * 4 + 2] = LinearToSrgb8(level[i].b);
                bytes[i * 4 + 3] = 255;
            }
            result.push_back(std::move(bytes));
        }
    }
    return result;
}

// -----------------------------------------------------------------------------
//  D3D12 の小さなヘルパー (d3dx12.h の代わり)
// -----------------------------------------------------------------------------
D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = type;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    return props;
}

D3D12_RESOURCE_DESC BufferDesc(UINT64 size)
{
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return desc;
}

D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return barrier;
}

D3D12_RASTERIZER_DESC DefaultRasterizer(D3D12_CULL_MODE cull)
{
    D3D12_RASTERIZER_DESC desc = {};
    desc.FillMode = D3D12_FILL_MODE_SOLID;
    desc.CullMode = cull;
    desc.FrontCounterClockwise = FALSE;
    desc.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    desc.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    desc.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    desc.DepthClipEnable = TRUE;
    return desc;
}

D3D12_BLEND_DESC DefaultBlend()
{
    D3D12_BLEND_DESC desc = {};
    for (auto& rt : desc.RenderTarget)
    {
        rt.BlendEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    return desc;
}

// -----------------------------------------------------------------------------
//  アプリケーション本体
// -----------------------------------------------------------------------------
class EnvironmentMappingApp
{
public:
    void Initialize(HWND hwnd, UINT width, UINT height);
    void Shutdown();
    void Tick();
    void OnResize(UINT width, UINT height);
    void OnKeyDown(WPARAM key);
    void OnMouseDown(int x, int y) { m_dragging = true; m_lastMouseX = x; m_lastMouseY = y; }
    void OnMouseUp() { m_dragging = false; }
    void OnMouseMove(int x, int y);
    void OnMouseWheel(int delta);
    bool IsInitialized() const { return m_device != nullptr; }

private:
    void CreateDevice();
    void CreateSwapChainAndHeaps();
    void CreateSizeDependentResources();
    void CreateRootSignatureAndPipelines();
    void CreateMeshes();
    void CreateEnvironmentCubeMap();
    void CreateConstantBuffer();
    void Update(float deltaTime);
    void Render();
    void WaitForGpu();
    void UpdateTitle();

    HWND m_hwnd = nullptr;
    UINT m_width = 0;
    UINT m_height = 0;

    ComPtr<IDXGIFactory6>             m_factory;
    ComPtr<ID3D12Device>              m_device;
    ComPtr<ID3D12CommandQueue>        m_queue;
    ComPtr<IDXGISwapChain3>           m_swapChain;
    ComPtr<ID3D12DescriptorHeap>      m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap>      m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap>      m_srvHeap;
    ComPtr<ID3D12Resource>            m_backBuffers[kFrameCount];
    ComPtr<ID3D12Resource>            m_depthBuffer;
    ComPtr<ID3D12CommandAllocator>    m_allocator;
    ComPtr<ID3D12GraphicsCommandList> m_commandList;
    ComPtr<ID3D12Fence>               m_fence;
    UINT64                            m_fenceValue = 0;
    HANDLE                            m_fenceEvent = nullptr;
    UINT                              m_rtvDescriptorSize = 0;
    UINT                              m_frameIndex = 0;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_skyboxPso;
    ComPtr<ID3D12PipelineState> m_objectPso;

    ComPtr<ID3D12Resource>   m_vertexBuffer;
    ComPtr<ID3D12Resource>   m_indexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vbView = {};
    D3D12_INDEX_BUFFER_VIEW  m_ibView = {};

    struct SubMesh
    {
        UINT indexCount;
        UINT startIndex;
        INT  baseVertex;
    };
    SubMesh m_sphere = {};
    SubMesh m_torus = {};

    ComPtr<ID3D12Resource> m_cubeMap;
    ComPtr<ID3D12Resource> m_constantBuffer;
    uint8_t*               m_constantData = nullptr;

    // カメラ・状態
    float m_yaw = 0.6f;
    float m_pitch = 0.15f;
    float m_distance = 6.0f;
    bool  m_dragging = false;
    int   m_lastMouseX = 0;
    int   m_lastMouseY = 0;
    UINT  m_mode = 2;
    float m_eta = 1.52f;
    float m_roughness = 0.35f;
    bool  m_paused = false;
    float m_time = 0.0f;
    float m_objectAngle = 0.0f;

    LARGE_INTEGER m_qpcFrequency = {};
    LARGE_INTEGER m_qpcLast = {};
    float m_fpsTimer = 0.0f;
    UINT  m_fpsFrames = 0;
    float m_fps = 0.0f;
};

void EnvironmentMappingApp::Initialize(HWND hwnd, UINT width, UINT height)
{
    m_hwnd = hwnd;
    m_width = std::max(1u, width);
    m_height = std::max(1u, height);

    CreateDevice();
    CreateSwapChainAndHeaps();
    CreateSizeDependentResources();
    CreateRootSignatureAndPipelines();
    CreateConstantBuffer();
    CreateMeshes();
    CreateEnvironmentCubeMap();

    QueryPerformanceFrequency(&m_qpcFrequency);
    QueryPerformanceCounter(&m_qpcLast);
    UpdateTitle();
}

void EnvironmentMappingApp::CreateDevice()
{
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        {
            debug->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory)), "CreateDXGIFactory2");

    // 高性能 GPU を優先して選択 (ソフトウェアアダプターは除外)
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; m_factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
        {
            continue;
        }
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
        {
            break;
        }
    }
    if (!m_device)
    {
        // 対応 GPU が無い場合は WARP (ソフトウェアラスタライザ) にフォールバック
        ComPtr<IDXGIAdapter> warp;
        ThrowIfFailed(m_factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
        ThrowIfFailed(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)), "D3D12CreateDevice (WARP)");
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue)), "CreateCommandQueue");

    ThrowIfFailed(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator)), "CreateCommandAllocator");
    ThrowIfFailed(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr, IID_PPV_ARGS(&m_commandList)), "CreateCommandList");
    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent)
    {
        ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()), "CreateEvent");
    }
}

void EnvironmentMappingApp::CreateSwapChainAndHeaps()
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = m_width;
    desc.Height = m_height;
    desc.Format = kBackBufferFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kFrameCount;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain1;
    ThrowIfFailed(m_factory->CreateSwapChainForHwnd(m_queue.Get(), m_hwnd, &desc, nullptr, nullptr, &swapChain1), "CreateSwapChainForHwnd");
    ThrowIfFailed(m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
    ThrowIfFailed(swapChain1.As(&m_swapChain), "IDXGISwapChain3");

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = kFrameCount;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)), "CreateDescriptorHeap (RTV)");
    m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
    dsvHeapDesc.NumDescriptors = 1;
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)), "CreateDescriptorHeap (DSV)");

    D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc = {};
    srvHeapDesc.NumDescriptors = 1;
    srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)), "CreateDescriptorHeap (SRV)");
}

void EnvironmentMappingApp::CreateSizeDependentResources()
{
    // バックバッファの RTV (sRGB ビューで書き込み、自動でガンマ補正させる)
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = kRtvFormat;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])), "GetBuffer");
        m_device->CreateRenderTargetView(m_backBuffers[i].Get(), &rtvDesc, rtvHandle);
        rtvHandle.ptr += m_rtvDescriptorSize;
    }
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();

    // 深度バッファ
    D3D12_RESOURCE_DESC depthDesc = {};
    depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depthDesc.Width = m_width;
    depthDesc.Height = m_height;
    depthDesc.DepthOrArraySize = 1;
    depthDesc.MipLevels = 1;
    depthDesc.Format = kDepthFormat;
    depthDesc.SampleDesc.Count = 1;
    depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clear = {};
    clear.Format = kDepthFormat;
    clear.DepthStencil.Depth = 1.0f;

    const D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ThrowIfFailed(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&m_depthBuffer)), "CreateCommittedResource (Depth)");

    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = kDepthFormat;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    m_device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void EnvironmentMappingApp::CreateRootSignatureAndPipelines()
{
    // ルートシグネチャ: [0] ルート CBV (b0), [1] SRV テーブル (t0), 静的サンプラー (s0)
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1;
    srvRange.BaseShaderRegister = 0;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = _countof(params);
    rootDesc.pParameters = params;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &sampler;
    rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(hr) && error)
    {
        OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
    }
    ThrowIfFailed(hr, "D3D12SerializeRootSignature");
    ThrowIfFailed(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_rootSignature)), "CreateRootSignature");

    // --- スカイボックス PSO (入力レイアウト無し・深度テスト無し) ---
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sky = {};
    sky.pRootSignature = m_rootSignature.Get();
    sky.VS = { g_SkyboxVS, sizeof(g_SkyboxVS) };
    sky.PS = { g_SkyboxPS, sizeof(g_SkyboxPS) };
    sky.BlendState = DefaultBlend();
    sky.SampleMask = UINT_MAX;
    sky.RasterizerState = DefaultRasterizer(D3D12_CULL_MODE_NONE);
    sky.DepthStencilState.DepthEnable = FALSE;
    sky.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    sky.NumRenderTargets = 1;
    sky.RTVFormats[0] = kRtvFormat;
    sky.DSVFormat = kDepthFormat;
    sky.SampleDesc.Count = 1;
    ThrowIfFailed(m_device->CreateGraphicsPipelineState(&sky, IID_PPV_ARGS(&m_skyboxPso)), "CreateGraphicsPipelineState (Skybox)");

    // --- オブジェクト PSO ---
    const D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal),   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC obj = sky;
    obj.InputLayout = { inputLayout, _countof(inputLayout) };
    obj.VS = { g_ObjectVS, sizeof(g_ObjectVS) };
    obj.PS = { g_ObjectPS, sizeof(g_ObjectPS) };
    obj.RasterizerState = DefaultRasterizer(D3D12_CULL_MODE_BACK);
    obj.DepthStencilState.DepthEnable = TRUE;
    obj.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    obj.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    ThrowIfFailed(m_device->CreateGraphicsPipelineState(&obj, IID_PPV_ARGS(&m_objectPso)), "CreateGraphicsPipelineState (Object)");
}

void EnvironmentMappingApp::CreateConstantBuffer()
{
    // 毎フレーム GPU の完了を待つ簡易構成なので、1 フレーム分の領域を使い回す
    const UINT64 size = sizeof(DrawConstants) * kMaxDraws;
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC desc = BufferDesc(size);
    ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_constantBuffer)), "CreateCommittedResource (CB)");

    const D3D12_RANGE noRead = { 0, 0 };
    ThrowIfFailed(m_constantBuffer->Map(0, &noRead, reinterpret_cast<void**>(&m_constantData)), "Map (CB)");
}

void EnvironmentMappingApp::CreateMeshes()
{
    const MeshData sphere = CreateSphere(1.0f, 96, 64);
    const MeshData torus = CreateTorus(0.85f, 0.35f, 96, 48);

    std::vector<Vertex> vertices = sphere.vertices;
    vertices.insert(vertices.end(), torus.vertices.begin(), torus.vertices.end());
    std::vector<uint32_t> indices = sphere.indices;
    indices.insert(indices.end(), torus.indices.begin(), torus.indices.end());

    m_sphere = { static_cast<UINT>(sphere.indices.size()), 0, 0 };
    m_torus = { static_cast<UINT>(torus.indices.size()), static_cast<UINT>(sphere.indices.size()), static_cast<INT>(sphere.vertices.size()) };

    // サンプルを簡潔にするため、頂点/インデックスはアップロードヒープに直接置く
    auto createBuffer = [&](const void* data, size_t size, ComPtr<ID3D12Resource>& out)
    {
        const D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC desc = BufferDesc(size);
        ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)), "CreateCommittedResource (Mesh)");
        void* mapped = nullptr;
        const D3D12_RANGE noRead = { 0, 0 };
        ThrowIfFailed(out->Map(0, &noRead, &mapped), "Map (Mesh)");
        memcpy(mapped, data, size);
        out->Unmap(0, nullptr);
    };

    const size_t vbSize = vertices.size() * sizeof(Vertex);
    const size_t ibSize = indices.size() * sizeof(uint32_t);
    createBuffer(vertices.data(), vbSize, m_vertexBuffer);
    createBuffer(indices.data(), ibSize, m_indexBuffer);

    m_vbView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
    m_vbView.SizeInBytes = static_cast<UINT>(vbSize);
    m_vbView.StrideInBytes = sizeof(Vertex);

    m_ibView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
    m_ibView.SizeInBytes = static_cast<UINT>(ibSize);
    m_ibView.Format = DXGI_FORMAT_R32_UINT;
}

void EnvironmentMappingApp::CreateEnvironmentCubeMap()
{
    UINT mipLevels = 1;
    while ((kCubeSize >> mipLevels) > 0)
    {
        ++mipLevels;
    }

    // --- テクスチャ本体 (6 面の Texture2DArray として作成し、TextureCube ビューで参照) ---
    D3D12_RESOURCE_DESC texDesc = {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = kCubeSize;
    texDesc.Height = kCubeSize;
    texDesc.DepthOrArraySize = 6;
    texDesc.MipLevels = static_cast<UINT16>(mipLevels);
    texDesc.Format = kCubeFormat;
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    const D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ThrowIfFailed(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_cubeMap)), "CreateCommittedResource (CubeMap)");

    // --- アップロード用バッファに全サブリソースを詰める ---
    const UINT subresourceCount = 6 * mipLevels;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subresourceCount);
    std::vector<UINT> rowCounts(subresourceCount);
    std::vector<UINT64> rowSizes(subresourceCount);
    UINT64 uploadSize = 0;
    m_device->GetCopyableFootprints(&texDesc, 0, subresourceCount, 0, footprints.data(), rowCounts.data(), rowSizes.data(), &uploadSize);

    ComPtr<ID3D12Resource> upload;
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC uploadDesc = BufferDesc(uploadSize);
    ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)), "CreateCommittedResource (CubeMap upload)");

    const auto pixels = GenerateCubeMap(kCubeSize, mipLevels); // [face * mipLevels + mip]

    uint8_t* mapped = nullptr;
    const D3D12_RANGE noRead = { 0, 0 };
    ThrowIfFailed(upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped)), "Map (CubeMap upload)");
    for (UINT sub = 0; sub < subresourceCount; ++sub)
    {
        // サブリソース番号 = mip + face * mipLevels なので、生成データと同じ並び
        const auto& src = pixels[sub];
        const auto& fp = footprints[sub];
        for (UINT row = 0; row < rowCounts[sub]; ++row)
        {
            memcpy(mapped + fp.Offset + static_cast<UINT64>(row) * fp.Footprint.RowPitch,
                   src.data() + static_cast<size_t>(row) * rowSizes[sub],
                   static_cast<size_t>(rowSizes[sub]));
        }
    }
    upload->Unmap(0, nullptr);

    // --- GPU 上でコピー ---
    ThrowIfFailed(m_allocator->Reset(), "CommandAllocator::Reset");
    ThrowIfFailed(m_commandList->Reset(m_allocator.Get(), nullptr), "CommandList::Reset");
    for (UINT sub = 0; sub < subresourceCount; ++sub)
    {
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = m_cubeMap.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = sub;

        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprints[sub];

        m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const auto barrier = TransitionBarrier(m_cubeMap.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    m_commandList->ResourceBarrier(1, &barrier);
    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");

    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_queue->ExecuteCommandLists(1, lists);
    WaitForGpu(); // upload バッファを解放する前に完了を待つ

    // --- TextureCube の SRV ---
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = kCubeFormat;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.TextureCube.MipLevels = mipLevels;
    srvDesc.TextureCube.MostDetailedMip = 0;
    m_device->CreateShaderResourceView(m_cubeMap.Get(), &srvDesc, m_srvHeap->GetCPUDescriptorHandleForHeapStart());
}

void EnvironmentMappingApp::WaitForGpu()
{
    const UINT64 value = ++m_fenceValue;
    ThrowIfFailed(m_queue->Signal(m_fence.Get(), value), "CommandQueue::Signal");
    if (m_fence->GetCompletedValue() < value)
    {
        ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

void EnvironmentMappingApp::OnResize(UINT width, UINT height)
{
    if (!m_swapChain || width == 0 || height == 0 || (width == m_width && height == m_height))
    {
        return;
    }
    WaitForGpu();
    for (auto& buffer : m_backBuffers)
    {
        buffer.Reset();
    }
    m_depthBuffer.Reset();

    m_width = width;
    m_height = height;
    ThrowIfFailed(m_swapChain->ResizeBuffers(kFrameCount, m_width, m_height, kBackBufferFormat, 0), "ResizeBuffers");
    CreateSizeDependentResources();
}

void EnvironmentMappingApp::OnKeyDown(WPARAM key)
{
    switch (key)
    {
    case '1': case '2': case '3': case '4':
        m_mode = static_cast<UINT>(key - '1');
        break;
    case VK_UP:    m_eta = std::min(m_eta + 0.02f, 2.5f); break;
    case VK_DOWN:  m_eta = std::max(m_eta - 0.02f, 1.05f); break;
    case VK_RIGHT: m_roughness = std::min(m_roughness + 0.05f, 1.0f); break;
    case VK_LEFT:  m_roughness = std::max(m_roughness - 0.05f, 0.0f); break;
    case VK_SPACE: m_paused = !m_paused; break;
    case VK_ESCAPE: PostMessageW(m_hwnd, WM_CLOSE, 0, 0); return;
    default: return;
    }
    UpdateTitle();
}

void EnvironmentMappingApp::OnMouseMove(int x, int y)
{
    if (!m_dragging)
    {
        return;
    }
    m_yaw += (x - m_lastMouseX) * 0.008f;
    m_pitch += (y - m_lastMouseY) * 0.008f;
    m_pitch = std::clamp(m_pitch, -1.45f, 1.45f);
    m_lastMouseX = x;
    m_lastMouseY = y;
}

void EnvironmentMappingApp::OnMouseWheel(int delta)
{
    m_distance *= (delta > 0) ? 0.9f : 1.1f;
    m_distance = std::clamp(m_distance, 2.5f, 20.0f);
}

void EnvironmentMappingApp::UpdateTitle()
{
    wchar_t title[256];
    swprintf_s(title, L"DX12 環境マッピング  |  %s  |  屈折率 %.2f  |  粗さ %.2f  |  %.0f FPS%s",
        kModeNames[m_mode], m_eta, m_roughness, m_fps, m_paused ? L"  |  一時停止中" : L"");
    SetWindowTextW(m_hwnd, title);
}

void EnvironmentMappingApp::Tick()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - m_qpcLast.QuadPart) / static_cast<float>(m_qpcFrequency.QuadPart);
    m_qpcLast = now;
    dt = std::min(dt, 0.1f);

    m_fpsTimer += dt;
    ++m_fpsFrames;
    if (m_fpsTimer >= 0.5f)
    {
        m_fps = m_fpsFrames / m_fpsTimer;
        m_fpsTimer = 0.0f;
        m_fpsFrames = 0;
        UpdateTitle();
    }

    Update(dt);
    Render();
}

void EnvironmentMappingApp::Update(float deltaTime)
{
    m_time += deltaTime;
    if (!m_paused)
    {
        m_objectAngle += deltaTime * 0.6f;
    }
}

void EnvironmentMappingApp::Render()
{
    // ---- 行列 ----
    const XMVECTOR target = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    const XMVECTOR eye = XMVectorSet(
        m_distance * std::cos(m_pitch) * std::sin(m_yaw),
        m_distance * std::sin(m_pitch),
        -m_distance * std::cos(m_pitch) * std::cos(m_yaw), 1.0f);
    const XMMATRIX view = XMMatrixLookAtLH(eye, target, XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
    const float aspect = static_cast<float>(m_width) / static_cast<float>(m_height);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(55.0f), aspect, 0.1f, 100.0f);
    const XMMATRIX viewProj = view * proj;
    const XMMATRIX invViewProj = XMMatrixInverse(nullptr, viewProj);

    // ---- 定数バッファへの書き込み ----
    UINT drawCount = 0;
    auto writeConstants = [&](const XMMATRIX& world) -> D3D12_GPU_VIRTUAL_ADDRESS
    {
        DrawConstants c = {};
        XMStoreFloat4x4(&c.world, XMMatrixTranspose(world)); // HLSL 側は mul(v, M) で使う
        XMStoreFloat4x4(&c.viewProj, XMMatrixTranspose(viewProj));
        XMStoreFloat4x4(&c.invViewProj, XMMatrixTranspose(invViewProj));
        XMStoreFloat3(&c.cameraPos, eye);
        c.time = m_time;
        c.baseColor = (m_mode == 1) ? XMFLOAT4(0.92f, 0.97f, 1.0f, m_roughness) : XMFLOAT4(1.0f, 1.0f, 1.0f, m_roughness);
        c.mode = m_mode;
        c.eta = m_eta;

        const UINT slot = drawCount++;
        memcpy(m_constantData + slot * sizeof(DrawConstants), &c, sizeof(c));
        return m_constantBuffer->GetGPUVirtualAddress() + slot * sizeof(DrawConstants);
    };

    // ---- コマンド記録 ----
    ThrowIfFailed(m_allocator->Reset(), "CommandAllocator::Reset");
    ThrowIfFailed(m_commandList->Reset(m_allocator.Get(), m_skyboxPso.Get()), "CommandList::Reset");

    ID3D12Resource* backBuffer = m_backBuffers[m_frameIndex].Get();
    auto toRender = TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_commandList->ResourceBarrier(1, &toRender);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(m_frameIndex) * m_rtvDescriptorSize;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();

    const float clearColor[] = { 0.0f, 0.0f, 0.0f, 1.0f };
    m_commandList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    m_commandList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
    m_commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f };
    const D3D12_RECT scissor = { 0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height) };
    m_commandList->RSSetViewports(1, &viewport);
    m_commandList->RSSetScissorRects(1, &scissor);

    m_commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
    m_commandList->SetDescriptorHeaps(1, heaps);
    m_commandList->SetGraphicsRootDescriptorTable(1, m_srvHeap->GetGPUDescriptorHandleForHeapStart());
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // 1) スカイボックス (フルスクリーン三角形)
    m_commandList->SetGraphicsRootConstantBufferView(0, writeConstants(XMMatrixIdentity()));
    m_commandList->DrawInstanced(3, 1, 0, 0);

    // 2) 環境マッピングされたオブジェクト
    m_commandList->SetPipelineState(m_objectPso.Get());
    m_commandList->IASetVertexBuffers(0, 1, &m_vbView);
    m_commandList->IASetIndexBuffer(&m_ibView);

    const float a = m_objectAngle;
    const XMMATRIX sphereWorld = XMMatrixRotationY(a * 0.5f) * XMMatrixTranslation(-1.4f, 0.0f, 0.0f);
    m_commandList->SetGraphicsRootConstantBufferView(0, writeConstants(sphereWorld));
    m_commandList->DrawIndexedInstanced(m_sphere.indexCount, 1, m_sphere.startIndex, m_sphere.baseVertex, 0);

    const XMMATRIX torusWorld = XMMatrixRotationX(a * 1.3f) * XMMatrixRotationZ(a * 0.7f) * XMMatrixTranslation(1.5f, 0.0f, 0.0f);
    m_commandList->SetGraphicsRootConstantBufferView(0, writeConstants(torusWorld));
    m_commandList->DrawIndexedInstanced(m_torus.indexCount, 1, m_torus.startIndex, m_torus.baseVertex, 0);

    auto toPresent = TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    m_commandList->ResourceBarrier(1, &toPresent);
    ThrowIfFailed(m_commandList->Close(), "CommandList::Close");

    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_queue->ExecuteCommandLists(1, lists);
    ThrowIfFailed(m_swapChain->Present(1, 0), "Present");

    // 学習用に分かりやすさを優先し、毎フレーム GPU の完了を待つ
    WaitForGpu();
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
}

void EnvironmentMappingApp::Shutdown()
{
    if (m_queue && m_fence && m_fenceEvent)
    {
        try { WaitForGpu(); } catch (...) {}
    }
    if (m_constantBuffer)
    {
        m_constantBuffer->Unmap(0, nullptr);
    }
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
}

// -----------------------------------------------------------------------------
//  ウィンドウ
// -----------------------------------------------------------------------------
EnvironmentMappingApp* g_app = nullptr;
bool g_minimized = false;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_SIZE:
        g_minimized = (wParam == SIZE_MINIMIZED);
        if (g_app && g_app->IsInitialized() && !g_minimized)
        {
            g_app->OnResize(LOWORD(lParam), HIWORD(lParam));
        }
        return 0;
    case WM_KEYDOWN:
        if (g_app) g_app->OnKeyDown(wParam);
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        if (g_app) g_app->OnMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        if (g_app) g_app->OnMouseUp();
        return 0;
    case WM_MOUSEMOVE:
        if (g_app) g_app->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_MOUSEWHEEL:
        if (g_app) g_app->OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"DX12EnvironmentMappingWindow";
    RegisterClassExW(&wc);

    RECT rect = { 0, 0, 1280, 720 };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DX12 環境マッピング", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);
    if (!hwnd)
    {
        return 1;
    }

    EnvironmentMappingApp app;
    g_app = &app;
    int exitCode = 0;
    try
    {
        RECT client;
        GetClientRect(hwnd, &client);
        app.Initialize(hwnd, client.right - client.left, client.bottom - client.top);
        ShowWindow(hwnd, nCmdShow);

        MSG msg = {};
        while (msg.message != WM_QUIT)
        {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            else if (!g_minimized)
            {
                app.Tick();
            }
            else
            {
                WaitMessage();
            }
        }
        exitCode = static_cast<int>(msg.wParam);
    }
    catch (const std::exception& e)
    {
        const int len = MultiByteToWideChar(CP_UTF8, 0, e.what(), -1, nullptr, 0);
        std::wstring message(static_cast<size_t>(std::max(len, 1)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, e.what(), -1, message.data(), len);
        MessageBoxW(hwnd, message.c_str(), L"エラー", MB_OK | MB_ICONERROR);
        exitCode = 1;
    }

    app.Shutdown();
    g_app = nullptr;
    return exitCode;
}
