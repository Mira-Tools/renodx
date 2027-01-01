// A small DirectX program with the passes of a game, for wuwa_smoke.cjs to load ReShade and the add-on into. It draws
// the same still picture every frame, on a desktop of its own, and writes what was presented.
//   wuwa_smoke.exe <dx11 | dx12> <card | software> <ReShade64.dll or -> <picture file> [folder with compiled shaders]
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static constexpr UINT WIDTH = 640, HEIGHT = 360, TABLE = 32, BUFFERS = 2;

// The scene, a pass that reads it through a color table, and the copy to the screen. Dithered, so that a change of
// format or rounding anywhere shows. The white square is what other colors on the screen are compared with.
static const char* const SOURCE = R"(
Texture2D<float4> t0 : register(t0);
Texture3D<float4> t1 : register(t1);
SamplerState s0 : register(s0);
void vs(uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD) {
  uv = float2((id << 1) & 2, id & 2);
  position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 scene(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target {
  float noise = frac(sin(dot(floor(position.xy), float2(12.9898, 78.233))) * 43758.5453);
  return float4(uv, frac(uv.x * 7 + uv.y * 3), 1) + (noise - 0.5) / 64;
}
float4 table(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target { return float4(uv, frac(uv.x + uv.y), 1); }
float4 final(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target {
  float3 color = t0.Sample(s0, uv).rgb;
  return float4(lerp(color, t1.Sample(s0, float3(color.rg, 0.5 / 32)).rgb, 0.25), 1);
}
float4 copy(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target {
  if (all(position.xy >= 64) && all(position.xy < 96)) return 1;
  return t0.Sample(s0, uv);
}
)";

static void Check(HRESULT result, const char* what) {
  if (SUCCEEDED(result)) return;
  std::printf("failed: %s 0x%08lX\n", what, static_cast<unsigned long>(result));
  std::fflush(stdout);
  ExitProcess(3);
}

static ComPtr<ID3DBlob> Compile(const char* entry, const char* target) {
  ComPtr<ID3DBlob> code, messages;
  const HRESULT result = D3DCompile(SOURCE, std::strlen(SOURCE), nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
  if (FAILED(result) && messages) std::printf("%s\n", static_cast<const char*>(messages->GetBufferPointer()));
  Check(result, entry);
  return code;
}

static void Save(const char* path, const void* pixels, UINT pitch, UINT row, DXGI_FORMAT format) {
  std::ofstream file(path, std::ios::binary);
  const uint32_t header[4] = {static_cast<uint32_t>(format), WIDTH, HEIGHT, row};
  file.write(reinterpret_cast<const char*>(header), sizeof(header));
  for (UINT y = 0; y < HEIGHT; ++y) file.write(static_cast<const char*>(pixels) + size_t{y} * pitch, row);
}

static UINT RowBytes(DXGI_FORMAT format) { return WIDTH * (format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4); }

static DXGI_SWAP_CHAIN_DESC1 ScreenDesc() {
  DXGI_SWAP_CHAIN_DESC1 desc{};
  desc.Width = WIDTH, desc.Height = HEIGHT;
  desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = BUFFERS;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;  // keeps a presented buffer as it was
  return desc;
}

// ReShade shows its own banner for the first seconds, and the add-on gives up after 300 frames.
static bool Running(int frame) {
  static const ULONGLONG start = GetTickCount64();
  MSG message;
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
  return frame < 350 || GetTickCount64() - start < 8000;
}

static void Run12(HWND window, IDXGIFactory4* factory, IDXGIAdapter* adapter, const char* picture, const char* folder) {
  ComPtr<ID3D12Device> device;
  Check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "device");
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{};
  Check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "queue");
  ComPtr<IDXGISwapChain1> first;
  const auto screen_desc = ScreenDesc();
  Check(factory->CreateSwapChainForHwnd(queue.Get(), window, &screen_desc, nullptr, nullptr, &first), "swap chain");
  ComPtr<IDXGISwapChain3> screen;
  Check(first.As(&screen), "swap chain 3");

  ComPtr<ID3D12DescriptorHeap> targets, views;
  const D3D12_DESCRIPTOR_HEAP_DESC target_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8}, view_heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  Check(device->CreateDescriptorHeap(&target_heap, IID_PPV_ARGS(&targets)), "target heap");
  Check(device->CreateDescriptorHeap(&view_heap, IID_PPV_ARGS(&views)), "view heap");
  const UINT target_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), view_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const auto target = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{targets->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{index} * target_step}; };
  const auto view = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{index} * view_step}; };
  const auto table = [&](UINT index) { return D3D12_GPU_DESCRIPTOR_HANDLE{views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64{index} * view_step}; };

  const D3D12_HEAP_PROPERTIES local{D3D12_HEAP_TYPE_DEFAULT}, upload{D3D12_HEAP_TYPE_UPLOAD}, readback{D3D12_HEAP_TYPE_READBACK};
  const auto texture = [&](DXGI_FORMAT format, DXGI_FORMAT typed, D3D12_RESOURCE_DIMENSION dimension, UINT width, UINT height, UINT16 depth, UINT slot) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = dimension;
    desc.Width = width, desc.Height = height, desc.DepthOrArraySize = depth, desc.MipLevels = 1;
    desc.Format = format, desc.SampleDesc.Count = 1, desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> resource;
    Check(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&resource)), "texture");
    D3D12_RENDER_TARGET_VIEW_DESC target_desc{typed, depth > 1 ? D3D12_RTV_DIMENSION_TEXTURE3D : D3D12_RTV_DIMENSION_TEXTURE2D};
    if (depth > 1) target_desc.Texture3D.WSize = 1;
    device->CreateRenderTargetView(resource.Get(), &target_desc, target(slot));
    return resource;
  };
  // Sizes and formats of the targets RenoDX widens for this game: the scene, the picture before the screen, the table.
  const auto scene = texture(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_DIMENSION_TEXTURE2D, WIDTH, HEIGHT, 1, BUFFERS);
  const auto graded = texture(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_DIMENSION_TEXTURE2D, WIDTH, HEIGHT, 1, BUFFERS + 1);
  const auto colors = texture(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_DIMENSION_TEXTURE3D, TABLE, TABLE, TABLE, BUFFERS + 2);
  const auto bind = [&](ID3D12Resource* resource, DXGI_FORMAT format, bool deep, UINT slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{format, deep ? D3D12_SRV_DIMENSION_TEXTURE3D : D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    if (deep) desc.Texture3D.MipLevels = 1; else desc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(resource, &desc, view(slot));
  };
  // Slots 0 to 15: the own passes in pairs. From 16: the textures of a game shader, the last ones deep.
  for (UINT pass = 0; pass < 4; ++pass) {
    if (pass < 3) bind(scene.Get(), DXGI_FORMAT_R10G10B10A2_UNORM, false, pass * 2);
    else bind(graded.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, false, pass * 2);
    bind(colors.Get(), DXGI_FORMAT_R10G10B10A2_UNORM, true, pass * 2 + 1);
  }

  const auto signature = [&](UINT textures, UINT buffers) {
    std::vector<D3D12_ROOT_PARAMETER> parameters(1 + buffers);
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, textures};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range};
    for (UINT index = 0; index < buffers; ++index) parameters[1 + index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, parameters[1 + index].Descriptor.ShaderRegister = index;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(std::max(1u, textures));
    for (UINT index = 0; index < samplers.size(); ++index) {
      samplers[index].AddressU = samplers[index].AddressV = samplers[index].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      samplers[index].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
      samplers[index].ShaderRegister = index;
    }
    const D3D12_ROOT_SIGNATURE_DESC desc{static_cast<UINT>(parameters.size()), parameters.data(), static_cast<UINT>(samplers.size()), samplers.data()};
    ComPtr<ID3DBlob> blob, messages;
    Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages), "root signature blob");
    ComPtr<ID3D12RootSignature> result;
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&result)), "root signature");
    return result;
  };
  const auto pipeline = [&](ID3D12RootSignature* root, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel, DXGI_FORMAT format) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root, desc.VS = vertex, desc.PS = pixel;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = ~0u;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1, desc.RTVFormats[0] = format, desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> result;
    Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&result)), "pipeline");
    return result;
  };
  const auto root = signature(2, 0);
  const auto vertex = Compile("vs", "vs_5_1");
  const auto own = [&](const char* entry, DXGI_FORMAT format) {
    const auto pixel = Compile(entry, "ps_5_1");
    return pipeline(root.Get(), {vertex->GetBufferPointer(), vertex->GetBufferSize()}, {pixel->GetBufferPointer(), pixel->GetBufferSize()}, format);
  };
  const auto scene_pass = own("scene", DXGI_FORMAT_R10G10B10A2_UNORM), table_pass = own("table", DXGI_FORMAT_R10G10B10A2_UNORM);
  const auto final_pass = own("final", DXGI_FORMAT_R8G8B8A8_UNORM), copy_pass = own("copy", screen_desc.Format);

  // The game's shaders, each with the vertex shader its inputs ask for. They draw into the scene before it is drawn
  // over, so that the picture tells nothing about them but that they did no harm.
  struct Pass { ComPtr<ID3D12PipelineState> state; bool deep; };
  std::vector<Pass> foreign;
  const auto wide = signature(16, 8);
  if (folder != nullptr) {
    const auto load = [&](const std::filesystem::path& path) {
      std::ifstream file(path, std::ios::binary);
      return std::vector<char>{std::istreambuf_iterator<char>(file), {}};
    };
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
      const auto name = entry.path().filename().string();
      if (name.starts_with("vs_") || !name.ends_with(".cso")) continue;
      const bool deep = name.starts_with("table_");
      const auto pixel = load(entry.path()), own_vertex = load(std::filesystem::path(folder) / (deep ? "vs_table.cso" : "vs_output.cso"));
      foreign.push_back({pipeline(wide.Get(), {own_vertex.data(), own_vertex.size()}, {pixel.data(), pixel.size()}, DXGI_FORMAT_R10G10B10A2_UNORM), deep});
      const UINT base = 16 + 16 * static_cast<UINT>(foreign.size() - 1);
      if (base + 16 > 64) break;
      for (UINT slot = 0; slot < 16; ++slot) bind(!deep && slot >= 7 ? colors.Get() : graded.Get(), !deep && slot >= 7 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM, !deep && slot >= 7, base + slot);
    }
    std::printf("%zu shaders of the game\n", foreign.size());
  }
  D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
  ComPtr<ID3D12Resource> constants;
  Check(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants)), "constants");
  float* values = nullptr;
  Check(constants->Map(0, nullptr, reinterpret_cast<void**>(&values)), "constants map");
  for (size_t index = 0; index < 16384; ++index) values[index] = 0.5f;

  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
  Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "list");
  Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
  UINT64 value = 0;
  const auto submit = [&] {
    Check(list->Close(), "close");
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
  };
  const auto wait = [&] {
    Check(queue->Signal(fence.Get(), ++value), "signal");
    while (fence->GetCompletedValue() < value) Check(device->GetDeviceRemovedReason(), "device lost"), Sleep(0);
    Check(allocator->Reset(), "allocator reset");
    Check(list->Reset(allocator.Get(), nullptr), "list reset");
  };
  const auto move = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &barrier);
  };
  const auto draw = [&](ID3D12PipelineState* state, ID3D12Resource* into, D3D12_RESOURCE_STATES idle, UINT slot, UINT base, UINT width, UINT height) {
    move(into, idle, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto handle = target(slot);
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    const D3D12_RECT all{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &all);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetPipelineState(state);
    list->SetGraphicsRootDescriptorTable(0, table(base));
    list->DrawInstanced(3, 1, 0, 0);
    move(into, D3D12_RESOURCE_STATE_RENDER_TARGET, idle);
  };

  constexpr auto idle = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  UINT shown = 0;
  for (int frame = 0; Running(frame); ++frame) {
    if (frame > 0) Sleep(2);
    shown = screen->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> back;
    Check(screen->GetBuffer(shown, IID_PPV_ARGS(&back)), "back buffer");
    const D3D12_RENDER_TARGET_VIEW_DESC back_desc{screen_desc.Format, D3D12_RTV_DIMENSION_TEXTURE2D};
    device->CreateRenderTargetView(back.Get(), &back_desc, target(shown));
    ID3D12DescriptorHeap* heaps[] = {views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(wide.Get());
    for (UINT index = 0; index < 8; ++index) list->SetGraphicsRootConstantBufferView(1 + index, constants->GetGPUVirtualAddress());
    for (size_t index = 0; index < foreign.size(); ++index) {
      const auto& [state, deep] = foreign[index];
      if (deep) draw(state.Get(), colors.Get(), idle, BUFFERS + 2, 16 + 16 * static_cast<UINT>(index), TABLE, TABLE);
      else draw(state.Get(), scene.Get(), idle, BUFFERS, 16 + 16 * static_cast<UINT>(index), WIDTH, HEIGHT);
    }
    list->SetGraphicsRootSignature(root.Get());
    draw(table_pass.Get(), colors.Get(), idle, BUFFERS + 2, 0, TABLE, TABLE);
    draw(scene_pass.Get(), scene.Get(), idle, BUFFERS, 6, WIDTH, HEIGHT);
    draw(final_pass.Get(), graded.Get(), idle, BUFFERS + 1, 4, WIDTH, HEIGHT);
    draw(copy_pass.Get(), back.Get(), D3D12_RESOURCE_STATE_PRESENT, shown, 6, WIDTH, HEIGHT);
    submit();
    Check(screen->Present(0, 0), "present");
    wait();
  }
  ComPtr<ID3D12Resource> back;
  Check(screen->GetBuffer(shown, IID_PPV_ARGS(&back)), "back buffer");
  const auto format = back->GetDesc().Format;
  const UINT row = RowBytes(format), pitch = (row + 255) & ~255u;
  buffer.Width = UINT64{pitch} * HEIGHT;
  ComPtr<ID3D12Resource> pixels;
  Check(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pixels)), "readback");
  move(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION to{pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  to.PlacedFootprint = {0, {format, WIDTH, HEIGHT, 1, pitch}};
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
  move(back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
  submit();
  wait();
  void* data = nullptr;
  Check(pixels->Map(0, nullptr, &data), "readback map");
  Save(picture, data, pitch, row, format);
  Check(device->GetDeviceRemovedReason(), "device lost");
}

static void Run11(HWND window, IDXGIFactory4* factory, IDXGIAdapter* adapter, const char* picture) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  Check(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "device");
  ComPtr<IDXGISwapChain1> screen;
  const auto screen_desc = ScreenDesc();
  Check(factory->CreateSwapChainForHwnd(device.Get(), window, &screen_desc, nullptr, nullptr, &screen), "swap chain");
  struct Texture { ComPtr<ID3D11ShaderResourceView> view; ComPtr<ID3D11RenderTargetView> target; };
  const auto flat = [&](DXGI_FORMAT format, DXGI_FORMAT typed) {
    const D3D11_TEXTURE2D_DESC desc{WIDTH, HEIGHT, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
    ComPtr<ID3D11Texture2D> texture;
    Texture result;
    Check(device->CreateTexture2D(&desc, nullptr, &texture), "texture");
    const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, typed);
    const CD3D11_RENDER_TARGET_VIEW_DESC target(D3D11_RTV_DIMENSION_TEXTURE2D, typed);
    Check(device->CreateShaderResourceView(texture.Get(), &view, &result.view), "view");
    Check(device->CreateRenderTargetView(texture.Get(), &target, &result.target), "target");
    return result;
  };
  const auto scene = flat(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM), graded = flat(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM);
  Texture colors;
  {
    const D3D11_TEXTURE3D_DESC desc{TABLE, TABLE, TABLE, 1, DXGI_FORMAT_R10G10B10A2_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
    ComPtr<ID3D11Texture3D> texture;
    Check(device->CreateTexture3D(&desc, nullptr, &texture), "table");
    const CD3D11_RENDER_TARGET_VIEW_DESC target(D3D11_RTV_DIMENSION_TEXTURE3D, desc.Format, 0, 0, 1);
    Check(device->CreateShaderResourceView(texture.Get(), nullptr, &colors.view), "table view");
    Check(device->CreateRenderTargetView(texture.Get(), &target, &colors.target), "table target");
  }
  ComPtr<ID3D11VertexShader> vertex;
  const auto code = Compile("vs", "vs_5_0");
  Check(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vertex), "vertex shader");
  const auto pixel = [&](const char* entry) {
    const auto blob = Compile(entry, "ps_5_0");
    ComPtr<ID3D11PixelShader> shader;
    Check(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader), entry);
    return shader;
  };
  const auto scene_pass = pixel("scene"), table_pass = pixel("table"), final_pass = pixel("final"), copy_pass = pixel("copy");
  CD3D11_SAMPLER_DESC sampler_desc(D3D11_DEFAULT);
  sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  ComPtr<ID3D11SamplerState> sampler;
  Check(device->CreateSamplerState(&sampler_desc, &sampler), "sampler");
  const auto draw = [&](ID3D11PixelShader* shader, ID3D11RenderTargetView* into, ID3D11ShaderResourceView* from, UINT width, UINT height) {
    ID3D11ShaderResourceView* none[2] = {};
    context->PSSetShaderResources(0, 2, none);
    context->OMSetRenderTargets(1, &into, nullptr);
    ID3D11ShaderResourceView* views[2] = {from, from != nullptr ? colors.view.Get() : nullptr};
    context->PSSetShaderResources(0, 2, views);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertex.Get(), nullptr, 0);
    context->PSSetShader(shader, nullptr, 0);
    context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    context->Draw(3, 0);
  };
  ComPtr<ID3D11Texture2D> back;
  for (int frame = 0; Running(frame); ++frame) {
    if (frame > 0) Sleep(2);
    back.Reset();
    Check(screen->GetBuffer(0, IID_PPV_ARGS(&back)), "back buffer");
    ComPtr<ID3D11RenderTargetView> target;
    Check(device->CreateRenderTargetView(back.Get(), nullptr, &target), "back buffer target");
    draw(table_pass.Get(), colors.target.Get(), nullptr, TABLE, TABLE);
    draw(scene_pass.Get(), scene.target.Get(), nullptr, WIDTH, HEIGHT);
    draw(final_pass.Get(), graded.target.Get(), scene.view.Get(), WIDTH, HEIGHT);
    draw(copy_pass.Get(), target.Get(), graded.view.Get(), WIDTH, HEIGHT);
    Check(screen->Present(0, 0), "present");
  }
  // Now the oldest of the presented frames. All of them are alike.
  D3D11_TEXTURE2D_DESC desc;
  back.Reset();
  Check(screen->GetBuffer(0, IID_PPV_ARGS(&back)), "back buffer");
  back->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING, desc.BindFlags = 0, desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ, desc.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> pixels;
  Check(device->CreateTexture2D(&desc, nullptr, &pixels), "readback");
  context->CopyResource(pixels.Get(), back.Get());
  D3D11_MAPPED_SUBRESOURCE data;
  Check(context->Map(pixels.Get(), 0, D3D11_MAP_READ, 0, &data), "readback map");
  Save(picture, data.pData, data.RowPitch, RowBytes(desc.Format), desc.Format);
}

int main(int count, char** arguments) {
  if (count < 5) return 2;
  // A desktop nobody sees. The thread has to be on it before anything here or in ReShade opens a window.
  const HDESK desktop = CreateDesktopW((L"MiraWuwaSmoke" + std::to_wstring(GetCurrentProcessId())).c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
  if (desktop == nullptr || !SetThreadDesktop(desktop)) return std::printf("no desktop: %lu\n", GetLastError()), 2;
  if (std::string(arguments[3]) != "-" && LoadLibraryA(arguments[3]) == nullptr) return std::printf("ReShade: %lu\n", GetLastError()), 2;
  const HWND window = CreateWindowW(L"STATIC", L"Mira HDR smoke", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, WIDTH, HEIGHT, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  ComPtr<IDXGIFactory6> factory;
  Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "factory");
  ComPtr<IDXGIAdapter> adapter;
  if (std::string(arguments[2]) == "card") Check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)), "adapter");
  else Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "adapter");
  if (std::string(arguments[1]) == "dx12") Run12(window, factory.Get(), adapter.Get(), arguments[4], count > 5 ? arguments[5] : nullptr);
  else Run11(window, factory.Get(), adapter.Get(), arguments[4]);
  adapter.Reset();
  factory.Reset();
  DestroyWindow(window);
  std::printf("done\n");
  return 0;
}
