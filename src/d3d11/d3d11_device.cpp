#include "com/com_guid.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_interfaces.hpp"
#include "d3d11_multithread.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_class_linkage.hpp"
#include "d3d11_inspection.hpp"
#include "d3d11_context.hpp"
#include "d3d11_context_state.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline_cache.hpp"
#include "d3d11_private.h"
#include "d3d11_query.hpp"
#include "d3d11_swapchain.hpp"
#include "d3d11_state_object.hpp"
#include "dxgi_interfaces.h"
#include "../d3d10/d3d10_device.hpp"
#include "dxmt_command_queue.hpp"
#include "dxmt_device.hpp"
#include "dxmt_format.hpp"
#include "ftl.hpp"
#include "d3d11_resource.hpp"
#include "dxgi_object.hpp"
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include <algorithm>
#include <memory>
#include "d3d11_4.h"
#include "util_win32_compat.h"

namespace dxmt {

/* The GPU only reads dynamic resources, so they cannot have these */
constexpr UINT kGPUWriteBindFlags = D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_RENDER_TARGET |
                                    D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS;

/* Usage, bind flags and CPU access of a new resource as Windows accepts
   them: immutable resources need initial data and the GPU only reads them,
   dynamic ones are written only by the CPU, staging ones are only copied,
   and default ones have no CPU access unless the caller allows it */
inline bool
ValidateResourceUsage(
    D3D11_USAGE Usage, UINT BindFlags, UINT CPUAccessFlags, bool HasInitialData, bool DefaultCPUAccess
) {
  switch (Usage) {
  case D3D11_USAGE_DEFAULT:
    return !CPUAccessFlags || DefaultCPUAccess;
  case D3D11_USAGE_IMMUTABLE:
    return HasInitialData && BindFlags && !(BindFlags & kGPUWriteBindFlags) && !CPUAccessFlags;
  case D3D11_USAGE_DYNAMIC:
    return BindFlags && !(BindFlags & kGPUWriteBindFlags) && CPUAccessFlags == D3D11_CPU_ACCESS_WRITE;
  case D3D11_USAGE_STAGING:
    return !BindFlags && CPUAccessFlags;
  default:
    return false;
  }
}

/* Windows 8.1 and later accept CPU access for default buffers that are
   only shader resources or unordered access views, at feature level 11_0
   and above, and for default textures that are only shader resources,
   render targets or unordered access views */
constexpr UINT kDefaultCPUAccessBufferBindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
constexpr UINT kDefaultCPUAccessTextureBindFlags =
    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

/* Program types in the version token of a SHDR or SHEX chunk */
enum DXBCProgramType : uint32_t {
  DXBC_PIXEL_SHADER = 0,
  DXBC_VERTEX_SHADER = 1,
  DXBC_GEOMETRY_SHADER = 2,
  DXBC_HULL_SHADER = 3,
  DXBC_DOMAIN_SHADER = 4,
  DXBC_COMPUTE_SHADER = 5,
};

/* Whether the shader program of at most Length dwords declares the input
   SV_InnerCoverage */
inline bool
DeclaresInnerCoverage(const uint32_t *Program, size_t Length) {
  using namespace microsoft;
  if (Length < 2)
    return false;
  // The version and the length in dwords come first
  Length = std::min<size_t>(Length, Program[1]);
  for (size_t i = 2; i + 1 < Length;) {
    const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(Program[i]);
    if (opcode == D3D10_SB_OPCODE_DCL_INPUT &&
        DECODE_D3D10_SB_OPERAND_TYPE(Program[i + 1]) == D3D11_SB_OPERAND_TYPE_INNER_COVERAGE)
      return true;
    // Data and long declarations for class linkage have their length in the next dword
    const bool is_long = opcode == D3D10_SB_OPCODE_CUSTOMDATA ||
                         ((opcode == D3D11_SB_OPCODE_DCL_INTERFACE || opcode == D3D11_SB_OPCODE_DCL_FUNCTION_TABLE) &&
                          DECODE_IS_D3D10_SB_OPCODE_EXTENDED(Program[i]));
    const size_t size = is_long ? Program[i + 1] : DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(Program[i]);
    if (!size || size >= Length - i)
      return false;
    i += size;
  }
  return false;
}

/* What Windows checks before it creates a shader: a DXBC container with a
   shader program of the type asked for, of a shader model the feature level
   has (feature level 9 needs the level_9 variant of shader model 4), without
   inputs that the device does not have */
inline HRESULT
ValidateShaderBytecode(
    const void *pBytecode, SIZE_T Length, uint32_t ProgramTypeMask, D3D_FEATURE_LEVEL FeatureLevel
) {
  if (!pBytecode || Length < 32)
    return E_INVALIDARG;
  auto dwords = static_cast<const uint32_t *>(pBytecode);
  if (memcmp(pBytecode, "DXBC", 4))
    return E_INVALIDARG;
  uint32_t chunk_count = dwords[7];
  if (chunk_count > (Length - 32) / 4)
    return E_INVALIDARG;
  const uint32_t *version = nullptr;
  bool level_9 = false;
  for (uint32_t i = 0; i < chunk_count; i++) {
    uint32_t offset = dwords[8 + i];
    if (offset > Length - 12 || offset % 4)
      return E_INVALIDARG;
    auto chunk = static_cast<const char *>(pBytecode) + offset;
    if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4))
      version = reinterpret_cast<const uint32_t *>(chunk + 8);
    else if (!memcmp(chunk, "Aon9", 4))
      level_9 = true;
  }
  if (!version)
    return E_INVALIDARG;
  uint32_t program_type = *version >> 16;
  uint32_t major = (*version >> 4) & 0xf;
  if (program_type > DXBC_COMPUTE_SHADER || !(ProgramTypeMask & (1u << program_type)))
    return E_INVALIDARG;
  if (FeatureLevel < D3D_FEATURE_LEVEL_10_0)
    return level_9 ? S_OK : E_INVALIDARG;
  if (major > (FeatureLevel < D3D_FEATURE_LEVEL_11_0 ? 4u : 5u))
    return E_INVALIDARG;
  // Needs conservative rasterization of tier 3, and the device reports none
  if (program_type == DXBC_PIXEL_SHADER && DeclaresInnerCoverage(version, dwords + Length / 4 - version))
    return E_INVALIDARG;
  return S_OK;
}

/* Whether the bytecode is a DXBC container with an output signature and no
   shader program, as D3DGetOutputSignatureBlob returns it */
inline bool
IsOutputSignatureBlob(const void *pBytecode, SIZE_T Length) {
  if (!pBytecode || Length < 32)
    return false;
  auto dwords = static_cast<const uint32_t *>(pBytecode);
  if (memcmp(pBytecode, "DXBC", 4))
    return false;
  // The signature is read within the container size of the header
  if (dwords[6] > Length)
    return false;
  uint32_t chunk_count = dwords[7];
  if (chunk_count > (Length - 32) / 4)
    return false;
  bool signature = false;
  for (uint32_t i = 0; i < chunk_count; i++) {
    uint32_t offset = dwords[8 + i];
    if (offset > Length - 8 || offset % 4)
      return false;
    auto chunk = static_cast<const char *>(pBytecode) + offset;
    if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4) || !memcmp(chunk, "DXIL", 4))
      return false;
    if (!memcmp(chunk, "OSGN", 4) || !memcmp(chunk, "OSG5", 4) || !memcmp(chunk, "OSG1", 4))
      signature = true;
  }
  return signature;
}

template <typename DESC>
inline bool
ValidateTextureUsage(const DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData) {
  return ValidateResourceUsage(
      pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pInitialData != nullptr,
      pDesc->BindFlags && !(pDesc->BindFlags & ~kDefaultCPUAccessTextureBindFlags)
  );
}

/* A call without an output only validates its arguments */
template <typename DESC>
inline HRESULT
CheckTextureDescription(MTLD3D11Device *pDevice, const DESC *pDesc) {
  WMTTextureInfo info = {};
  DESC desc;
  return FAILED(CreateMTLTextureDescriptor(pDevice, pDesc, &desc, &info)) ? E_INVALIDARG : S_FALSE;
}

const GUID kRenderdocUUID = {0xa7aa6116,
                             0x9c8d,
                             0x4bba,
                             {0x90, 0x83, 0xb4, 0xd8, 0x16, 0xb7, 0x1b, 0x78}};
const GUID kPixUUID = {0x9f251514,
                       0x9d4d,
                       0x4902,
                       {0x9d, 0x60, 0x18, 0x98, 0x8a, 0xb7, 0xd4, 0xb5}};
const GUID kGpaUUID = {0xccffef16,
                       0x7b69,
                       0x468f,
                       {0xbc, 0xe3, 0xcd, 0x95, 0x33, 0x69, 0xa3, 0x9a}};

class MTLD3D11DeviceImpl final : public MTLD3D11Device,
                                 public IMTLD3D11DeviceExt,
                                 public IMTLContractD3D11Device,
                                 public IMTLSwapChainFactory {
friend class MTLD3D11DXGIDevice;
public:
  MTLD3D11DeviceImpl(
      MTLDXGIObject<IMTLDXGIDevice> *container, IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL FeatureLevel,
      UINT FeatureFlags, Device &device
  ) :
      container_(container),
      feature_level_(FeatureLevel),
      feature_flags_(FeatureFlags),
      features_(container->GetMTLDevice()),
      sampler_states_(this),
      rasterizer_states_(this),
      depthstencil_states_(this),
      device_(device),
      d3dmt_(static_cast<ID3D11Device *>(this), mutex) {
    commandlist_pool_ = InitializeCommandListPool(this);
    pipeline_cache_ = InitializePipelineCache(this);
    context_ = InitializeImmediateContext(this, device_.queue());
    d3d10_ = std::make_unique<MTLD3D10Device>(this, context_.get());
    d3d10_exposed_ = GetDirectXVersion() == 10;
    is_traced_ = !!::GetModuleHandle("dxgitrace.dll");
    format_inspector_.Inspect(GetMTLDevice());
  }

  ~MTLD3D11DeviceImpl() {
    // The command queue outlives this device, and its threads encode the
    // committed chunks with the pipelines and states the device owns, waiting
    // for their compilation. Commit what is left and wait until the queue has
    // finished every chunk before they are freed.
    // During DLL detach at process exit the other threads, the queue's
    // finish thread among them, are already gone: nothing would signal the
    // wait, and nothing is left to use what the device frees.
    if (!this_thread::isInModuleDetachment())
      context_->WaitUntilGPUIdle();
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) override {
    return container_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return container_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() override { return container_->Release(); }

  bool IsTraced() override { return is_traced_; }

  HRESULT STDMETHODCALLTYPE
  CreateBuffer(const D3D11_BUFFER_DESC *pDesc,
               const D3D11_SUBRESOURCE_DATA *pInitialData,
               ID3D11Buffer **ppBuffer) override {
    InitReturnPtr(ppBuffer);

    if (!pDesc)
      return E_INVALIDARG;

    if (pDesc->ByteWidth == 0 && !(pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILE_POOL))
      return E_INVALIDARG;

    // Initial data without memory to copy from is invalid
    if (pInitialData && !pInitialData->pSysMem)
      return E_INVALIDARG;

    if (!ValidateResourceUsage(
            pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pInitialData != nullptr,
            GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 && pDesc->BindFlags &&
                !(pDesc->BindFlags & ~kDefaultCPUAccessBufferBindFlags)
        ))
      return E_INVALIDARG;

    // Windows refuses a keyed mutex on a default buffer that the CPU can map
    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) && pDesc->Usage == D3D11_USAGE_DEFAULT &&
        pDesc->CPUAccessFlags)
      return E_INVALIDARG;

    // Raw views are shader resource or unordered access views of buffers
    // that are not structured; structures are whole dwords;
    // constant buffers are whole 16 byte constants
    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) {
      if (!(pDesc->BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) ||
          (pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
        return E_INVALIDARG;
    }
    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
      auto stride = pDesc->StructureByteStride;
      if (!stride || stride % 4)
        return E_INVALIDARG;
    }
    if ((pDesc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) && pDesc->ByteWidth % 16)
      return E_INVALIDARG;

    // Only structured buffers keep their stride
    D3D11_BUFFER_DESC desc = *pDesc;
    if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
      desc.StructureByteStride = 0;

    if (!ppBuffer)
      return S_FALSE;

    try {
      switch (desc.Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
      case D3D11_USAGE_DYNAMIC:
        return dxmt::CreateBuffer(this, &desc, pInitialData, ppBuffer);
      case D3D11_USAGE_STAGING:
        return CreateStagingBuffer(this, &desc, pInitialData, ppBuffer);
      default:
        DXMT_UNREACHABLE
      }
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture1D **ppTexture1D) override {

    InitReturnPtr(ppTexture1D);

    if (!pDesc)
      return E_INVALIDARG;

    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED)
      return E_INVALIDARG; // not supported yet

    if (!ValidateTextureUsage(pDesc, pInitialData))
      return E_INVALIDARG;

    if (!ppTexture1D)
      return CheckTextureDescription(this, pDesc);

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture1D(this, pDesc, pInitialData, ppTexture1D);
      case D3D11_USAGE_DYNAMIC: {
        if (pDesc->BindFlags & kGPUWriteBindFlags)
          return E_INVALIDARG;
        HRESULT hr = CreateDynamicLinearTexture1D(this, pDesc, pInitialData, ppTexture1D);
        if (SUCCEEDED(hr))
          return hr;
        return CreateDynamicTexture1D(this, pDesc, pInitialData, ppTexture1D);
      }
      case D3D11_USAGE_STAGING:
        if (pDesc->BindFlags != 0) {
          return E_INVALIDARG;
        }
        return CreateStagingTexture1D(this, pDesc, pInitialData, ppTexture1D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture2D **ppTexture2D) override {
    InitReturnPtr(ppTexture2D);

    if (!pDesc)
      return E_INVALIDARG;

    D3D11_TEXTURE2D_DESC1 desc1;
    UpgradeResourceDescription(pDesc, desc1);
    return CreateTexture2D1(&desc1, pInitialData,
                            (ID3D11Texture2D1 **)ppTexture2D);
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture3D **ppTexture3D) override {
    InitReturnPtr(ppTexture3D);

    if (!pDesc)
      return E_INVALIDARG;

    D3D11_TEXTURE3D_DESC1 desc1;
    UpgradeResourceDescription(pDesc, desc1);
    return CreateTexture3D1(&desc1, pInitialData,
                            (ID3D11Texture3D1 **)ppTexture3D);
  }

  HRESULT STDMETHODCALLTYPE CreateShaderResourceView(
      ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc,
      ID3D11ShaderResourceView **ppSRView) override {
    if (pDesc) {
      D3D11_SHADER_RESOURCE_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      return CreateShaderResourceView1(pResource, &desc1,
                                       (ID3D11ShaderResourceView1 **)ppSRView);
    }
    return CreateShaderResourceView1(pResource, nullptr,
                                     (ID3D11ShaderResourceView1 **)ppSRView);
  }

  HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc,
      ID3D11UnorderedAccessView **ppUAView) override {
    if (pDesc) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      return CreateUnorderedAccessView1(
          pResource, &desc1, (ID3D11UnorderedAccessView1 **)ppUAView);
    }
    return CreateUnorderedAccessView1(pResource, nullptr,
                                      (ID3D11UnorderedAccessView1 **)ppUAView);
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(
      ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC *pDesc,
      ID3D11RenderTargetView **ppRTView) override {
    if (pDesc) {
      D3D11_RENDER_TARGET_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      return CreateRenderTargetView1(pResource, &desc1,
                                     (ID3D11RenderTargetView1 **)ppRTView);
    }
    return CreateRenderTargetView1(pResource, nullptr,
                                   (ID3D11RenderTargetView1 **)ppRTView);
  }

  HRESULT STDMETHODCALLTYPE CreateDepthStencilView(
      ID3D11Resource *pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc,
      ID3D11DepthStencilView **ppDepthStencilView) override {
    InitReturnPtr(ppDepthStencilView);

    if (!pResource || FAILED(ValidateViewDescription(pResource, pDesc)))
      return E_INVALIDARG;

    if (!ppDepthStencilView)
      return S_FALSE;

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateDepthStencilView(pDesc, ppDepthStencilView);
  }

  HRESULT STDMETHODCALLTYPE CreateInputLayout(
      const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements,
      const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength,
      ID3D11InputLayout **ppInputLayout) override {
    InitReturnPtr(ppInputLayout);

    if (!pInputElementDescs)
      return E_INVALIDARG;
    if (!pShaderBytecodeWithInputSignature)
      return E_INVALIDARG;

    // TODO: must get shader reflection info

    if (!ppInputLayout) {
      return S_FALSE;
    }

    return pipeline_cache_->AddInputLayout(
        pShaderBytecodeWithInputSignature, BytecodeLength, pInputElementDescs, NumElements,
        (IMTLD3D11InputLayout **)ppInputLayout);
  }

  HRESULT STDMETHODCALLTYPE
  CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                     ID3D11ClassLinkage *pClassLinkage,
                     ID3D11VertexShader **ppVertexShader) override {
    InitReturnPtr(ppVertexShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_VERTEX_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    return pipeline_cache_->AddVertexShader(pShaderBytecode, BytecodeLength,
                                            ppVertexShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                       ID3D11ClassLinkage *pClassLinkage,
                       ID3D11GeometryShader **ppGeometryShader) override {
    InitReturnPtr(ppGeometryShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_GEOMETRY_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    if (!ppGeometryShader)
      return S_FALSE;

    return pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength,
                                              ppGeometryShader);
  }

  HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(
      const void *pShaderBytecode, SIZE_T BytecodeLength,
      const D3D11_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries,
      const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream,
      ID3D11ClassLinkage *pClassLinkage,
      ID3D11GeometryShader **ppGeometryShader) override {
    InitReturnPtr(ppGeometryShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateStreamOutputShader(
            pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, RasterizedStream
        )))
      return E_INVALIDARG;

    if (!ppGeometryShader)
      return S_FALSE;

    return CreateStreamOutputShader(
        pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, RasterizedStream,
        ppGeometryShader
    );
  }

  HRESULT
  CreateGeometryShaderWithStreamOutputD3D10(
      const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration,
      UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, ID3D11GeometryShader **ppGeometryShader
  ) override {
    InitReturnPtr(ppGeometryShader);

    if (FAILED(ValidateStreamOutputShader(
            pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, 0
        )))
      return E_INVALIDARG;

    if (!ppGeometryShader)
      return S_FALSE;

    // D3D10 rasterizes stream 0
    return CreateStreamOutputShader(
        pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, 0, ppGeometryShader
    );
  }

  HRESULT
  ValidateStreamOutputShader(
      const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration,
      UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream
  ) {
    // With a declaration, stream output also takes the output of a vertex or
    // domain shader, or only the output signature of the stage before
    if (!NumEntries || !IsOutputSignatureBlob(pShaderBytecode, BytecodeLength)) {
      uint32_t program_types = 1u << DXBC_GEOMETRY_SHADER;
      if (NumEntries)
        program_types |= (1u << DXBC_VERTEX_SHADER) | (1u << DXBC_DOMAIN_SHADER);
      if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, program_types, GetFeatureLevel())))
        return E_INVALIDARG;
    }
    return ValidateStreamOutputDeclaration(
        pShaderBytecode, BytecodeLength, pSODeclaration, NumEntries, pBufferStrides, NumStrides, RasterizedStream, GetFeatureLevel()
    );
  }

  HRESULT
  CreateStreamOutputShader(
      const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration,
      UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream,
      ID3D11GeometryShader **ppGeometryShader
  ) {
    if (!NumEntries)
      return pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength, ppGeometryShader);

    // A geometry shader streams out from the geometry pipeline. Without one,
    // the vertex shader's outputs are streamed out, which a geometry shader
    // that passes its vertices through does not change; the render target
    // array and viewport indices it passes through are taken from the vertex
    // shader's outputs, as without stream output.
    Shader *geometry_shader = nullptr;
    uint32_t gs_passthrough = ~0u;
    if (SUCCEEDED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_GEOMETRY_SHADER, GetFeatureLevel()))) {
      Com<ID3D11GeometryShader> shader;
      HRESULT hr = pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength, &shader);
      if (FAILED(hr))
        return hr;
      auto managed_shader = com_cast<IMTLD3D11Shader>(shader.ptr())->GetManagedShader();
      gs_passthrough = managed_shader->reflection().GeometryShader.GSPassThrough;
      if (gs_passthrough == ~0u)
        geometry_shader = managed_shader;
    }

    // FIXME: domain shader bytecode streams out the vertex shader's outputs
    WARN("Emulate stream output");

    Com<IMTLD3D11StreamOutputLayout> so_layout;
    HRESULT hr = pipeline_cache_->AddStreamOutputLayout(
        pShaderBytecode, BytecodeLength, NumEntries, pSODeclaration, NumStrides,
        pBufferStrides, RasterizedStream, geometry_shader, gs_passthrough, &so_layout);
    if (SUCCEEDED(hr))
      return so_layout->QueryInterface(IID_PPV_ARGS(ppGeometryShader));
    WARN("CreateGeometryShaderWithStreamOutput: stream output not supported, expect problem");
    return pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength,
                                              ppGeometryShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                    ID3D11ClassLinkage *pClassLinkage,
                    ID3D11PixelShader **ppPixelShader) override {
    InitReturnPtr(ppPixelShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_PIXEL_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    return pipeline_cache_->AddPixelShader(pShaderBytecode, BytecodeLength,
                                           ppPixelShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                   ID3D11ClassLinkage *pClassLinkage,
                   ID3D11HullShader **ppHullShader) override {
    InitReturnPtr(ppHullShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_HULL_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    if (!ppHullShader)
      return S_FALSE;

    return pipeline_cache_->AddHullShader(pShaderBytecode, BytecodeLength,
                                          ppHullShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                     ID3D11ClassLinkage *pClassLinkage,
                     ID3D11DomainShader **ppDomainShader) override {
    InitReturnPtr(ppDomainShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_DOMAIN_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    if (!ppDomainShader)
      return S_FALSE;

    return pipeline_cache_->AddDomainShader(pShaderBytecode, BytecodeLength,
                                            ppDomainShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                      ID3D11ClassLinkage *pClassLinkage,
                      ID3D11ComputeShader **ppComputeShader) override {
    InitReturnPtr(ppComputeShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    if (FAILED(ValidateShaderBytecode(pShaderBytecode, BytecodeLength, 1u << DXBC_COMPUTE_SHADER, GetFeatureLevel())))
      return E_INVALIDARG;

    return pipeline_cache_->AddComputeShader(pShaderBytecode, BytecodeLength,
                                             ppComputeShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateClassLinkage(ID3D11ClassLinkage **ppLinkage) override {
    *ppLinkage = ref(new MTLD3D11ClassLinkage(this));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc,
                   ID3D11BlendState **ppBlendState) override {
    InitReturnPtr(ppBlendState);
    if (!pBlendStateDesc)
      return E_INVALIDARG;

    ID3D11BlendState1 *pBlendState1;
    D3D11_BLEND_DESC1 desc;
    desc.AlphaToCoverageEnable = pBlendStateDesc->AlphaToCoverageEnable;
    desc.IndependentBlendEnable = pBlendStateDesc->IndependentBlendEnable;

    for (uint32_t i = 0; i < 8; i++) {
      desc.RenderTarget[i].BlendEnable =
          pBlendStateDesc->RenderTarget[i].BlendEnable;
      desc.RenderTarget[i].LogicOpEnable = FALSE;
      desc.RenderTarget[i].LogicOp = D3D11_LOGIC_OP_NOOP;
      desc.RenderTarget[i].SrcBlend = pBlendStateDesc->RenderTarget[i].SrcBlend;
      desc.RenderTarget[i].DestBlend =
          pBlendStateDesc->RenderTarget[i].DestBlend;
      desc.RenderTarget[i].BlendOp = pBlendStateDesc->RenderTarget[i].BlendOp;
      desc.RenderTarget[i].SrcBlendAlpha =
          pBlendStateDesc->RenderTarget[i].SrcBlendAlpha;
      desc.RenderTarget[i].DestBlendAlpha =
          pBlendStateDesc->RenderTarget[i].DestBlendAlpha;
      desc.RenderTarget[i].BlendOpAlpha =
          pBlendStateDesc->RenderTarget[i].BlendOpAlpha;
      desc.RenderTarget[i].RenderTargetWriteMask =
          pBlendStateDesc->RenderTarget[i].RenderTargetWriteMask;
    }
    auto hr = CreateBlendState1(&desc, ppBlendState ? &pBlendState1: nullptr);
    if (ppBlendState)
      *ppBlendState = pBlendState1;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE CreateDepthStencilState(
      const D3D11_DEPTH_STENCIL_DESC *pDesc,
      ID3D11DepthStencilState **ppDepthStencilState) override {
    return depthstencil_states_.CreateStateObject(
        pDesc, (IMTLD3D11DepthStencilState **)ppDepthStencilState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc,
                        ID3D11RasterizerState **ppRasterizerState) override {
    InitReturnPtr(ppRasterizerState);
    if (!pRasterizerDesc)
      return E_INVALIDARG;

    ID3D11RasterizerState2 *pRasterizerState;
    D3D11_RASTERIZER_DESC2 desc;
    desc.FillMode = pRasterizerDesc->FillMode;
    desc.CullMode = pRasterizerDesc->CullMode;
    desc.FrontCounterClockwise = pRasterizerDesc->FrontCounterClockwise;
    desc.DepthBias = pRasterizerDesc->DepthBias;
    desc.DepthBiasClamp = pRasterizerDesc->DepthBiasClamp;
    desc.SlopeScaledDepthBias = pRasterizerDesc->SlopeScaledDepthBias;
    desc.DepthClipEnable = pRasterizerDesc->DepthClipEnable;
    desc.ScissorEnable = pRasterizerDesc->ScissorEnable;
    desc.MultisampleEnable = pRasterizerDesc->MultisampleEnable;
    desc.AntialiasedLineEnable = pRasterizerDesc->AntialiasedLineEnable;
    desc.ForcedSampleCount = 0;
    desc.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    auto hr = CreateRasterizerState2(&desc, ppRasterizerState ? &pRasterizerState: nullptr);
    if (ppRasterizerState)
      *ppRasterizerState = pRasterizerState;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc,
                     ID3D11SamplerState **ppSamplerState) override {
    return sampler_states_.CreateStateObject(
        pSamplerDesc, (D3D11SamplerState **)ppSamplerState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery) override {
    InitReturnPtr(ppQuery);
    if (!pQueryDesc)
      return E_INVALIDARG;

    D3D11_QUERY_DESC1 desc;
    desc.Query = pQueryDesc->Query;
    desc.MiscFlags = pQueryDesc->MiscFlags;
    desc.ContextType = D3D11_CONTEXT_TYPE_ALL;
    return CreateQuery1(&desc, reinterpret_cast<ID3D11Query1 **>(ppQuery));
  }

  HRESULT STDMETHODCALLTYPE
  CreatePredicate(const D3D11_QUERY_DESC *pPredicateDesc,
                  ID3D11Predicate **ppPredicate) override {
    InitReturnPtr(ppPredicate);
    // The overflow predicates of single streams are predicates too, but
    // Windows creates them only through CreateQuery
    if (!pPredicateDesc || (pPredicateDesc->Query != D3D11_QUERY_OCCLUSION_PREDICATE &&
                            pPredicateDesc->Query != D3D11_QUERY_SO_OVERFLOW_PREDICATE))
      return E_INVALIDARG;
    return CreateQuery(pPredicateDesc,
                       reinterpret_cast<ID3D11Query **>(ppPredicate));
  }

  HRESULT STDMETHODCALLTYPE
  CreateCounter(const D3D11_COUNTER_DESC *pCounterDesc,
                ID3D11Counter **ppCounter) override {
    InitReturnPtr(ppCounter);
    WARN("CreateCounter: not supported");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext(
      UINT ContextFlags,
      ID3D11DeviceContext **ppDeferredContext) override{
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    if (hr == S_OK)
      *ppDeferredContext = static_cast<ID3D11DeviceContext *>(ppDeferredContext3);
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override {
    return ImportSharedTexture(this, hResource, ReturnedInterface, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
      CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) override {

    if (pFormatSupport) {
      *pFormatSupport = 0;
    }

    if (Format == DXGI_FORMAT_UNKNOWN) {
      *pFormatSupport = MaskFormatSupport(D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE);
      return S_OK;
    }

    // Windows fails with E_FAIL and no support for formats it does not know
    MTL_DXGI_FORMAT_DESC metal_format;
    if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), Format, metal_format))) {
      return E_FAIL;
    }

    UINT outFormatSupport = 0;

    if (metal_format.PixelFormat) {
      // All graphics and compute kernels can read or sample a texture with any pixel format.
      outFormatSupport |= D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
                          D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD |
                          D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;

      /* UNCHECKED */
      outFormatSupport |= D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT;
      if (!IsSubsampledFormat(metal_format.PixelFormat))
        outFormatSupport |= D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_MIP;
      if (!(metal_format.Flag & MTL_DXGI_FORMAT_BC))
        outFormatSupport |= D3D11_FORMAT_SUPPORT_TEXTURE1D;

      if (!IsSubsampledFormat(metal_format.PixelFormat) &&
          !(metal_format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER))) {
        outFormatSupport |= D3D11_FORMAT_SUPPORT_MIP_AUTOGEN;
      }

      if (metal_format.Flag & MTL_DXGI_FORMAT_BACKBUFFER) {
        outFormatSupport |= D3D11_FORMAT_SUPPORT_DISPLAY;
      }
    }

    if (metal_format.AttributeFormat) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
    }

    if (metal_format.PixelFormat == WMTPixelFormatR32Uint ||
        metal_format.PixelFormat == WMTPixelFormatR16Uint) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
    }

    auto Capability = GetMTLPixelFormatCapability(metal_format.PixelFormat);

    if (any_bit_set(Capability & FormatCapability::TextureBufferRead)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_BUFFER;
    }

    if (any_bit_set(Capability & FormatCapability::Color)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    }

    if (any_bit_set(Capability & FormatCapability::Blend)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_BLENDABLE;
    }

    if (any_bit_set(Capability & FormatCapability::DepthStencil)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL |
                          D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON |
                          D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;
    }

    if (any_bit_set(Capability & FormatCapability::Resolve)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
    }

    if (any_bit_set(Capability & FormatCapability::MSAA)) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    }

    if (!SupportsMultisampling(metal_format)) {
      outFormatSupport &= ~(D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE |
                            D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
    }

    // The R32 texels of an R32G32B32 buffer cannot be written as elements.
    // B8G8R8A8_UNORM has the bit for its textures: Metal writes those, but no
    // texture buffer, so a buffer refuses the view.
    if (any_bit_set(Capability & FormatCapability::Write) && metal_format.BytesPerTexel != 12) {
      outFormatSupport |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
    }

    if (Format == DXGI_FORMAT_R32_FLOAT || Format == DXGI_FORMAT_R32_UINT ||
        Format == DXGI_FORMAT_R32_SINT || Format == DXGI_FORMAT_R32G32_FLOAT ||
        Format == DXGI_FORMAT_R32G32_UINT ||
        Format == DXGI_FORMAT_R32G32_SINT ||
        Format == DXGI_FORMAT_R32G32B32_FLOAT ||
        Format == DXGI_FORMAT_R32G32B32_UINT ||
        Format == DXGI_FORMAT_R32G32B32_SINT ||
        Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
        Format == DXGI_FORMAT_R32G32B32A32_UINT ||
        Format == DXGI_FORMAT_R32G32B32A32_SINT)
      outFormatSupport |= D3D11_FORMAT_SUPPORT_SO_BUFFER;

    if (IsBufferOnlyFormat(metal_format)) {
      outFormatSupport &= D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER |
                          D3D11_FORMAT_SUPPORT_SO_BUFFER | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                          D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    }

    outFormatSupport = MaskFormatSupport(outFormatSupport);

    if (pFormatSupport) {
      *pFormatSupport = outFormatSupport;
    }

    return outFormatSupport ? S_OK : E_FAIL;
  }

  /* Leaves out what the device's feature level does not have */
  UINT
  MaskFormatSupport(UINT Support) {
    auto feature_level = GetFeatureLevel();
    if (feature_level < D3D_FEATURE_LEVEL_11_0)
      Support &= ~D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
    if (feature_level < D3D_FEATURE_LEVEL_10_1)
      Support &= ~(D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON);
    if (feature_level < D3D_FEATURE_LEVEL_10_0)
      Support &= ~(D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_BUFFER |
                   D3D11_FORMAT_SUPPORT_SO_BUFFER);
    return Support;
  }

  HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(
      DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels) override {
    return CheckMultisampleQualityLevels1(Format, SampleCount, 0,
                                          pNumQualityLevels);
  }

  void STDMETHODCALLTYPE
  CheckCounterInfo(D3D11_COUNTER_INFO *pCounterInfo) override {
    if (!pCounterInfo)
      return;
    pCounterInfo->LastDeviceDependentCounter = D3D11_COUNTER{D3D11_COUNTER_DEVICE_DEPENDENT_0};
    pCounterInfo->NumSimultaneousCounters = 0;
    pCounterInfo->NumDetectableParallelUnits = 0;
  }

  HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC *pDesc,
                                         D3D11_COUNTER_TYPE *pType,
                                         UINT *pActiveCounters, LPSTR szName,
                                         UINT *pNameLength, LPSTR szUnits,
                                         UINT *pUnitsLength,
                                         LPSTR szDescription,
                                         UINT *pDescriptionLength) override {
    WARN("CheckCounter: not supported");
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(D3D11_FEATURE Feature, void *pFeatureSupportData,
                      UINT FeatureSupportDataSize) override {
    switch (Feature) {
    // Format support queries are special in that they use in-out
    // structs
    case D3D11_FEATURE_FORMAT_SUPPORT: {
      auto info =
          static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT *>(pFeatureSupportData);

      if (FeatureSupportDataSize != sizeof(*info))
        return E_INVALIDARG;

      return CheckFormatSupport(info->InFormat, &info->OutFormatSupport);
    }
    case D3D11_FEATURE_FORMAT_SUPPORT2: {
      auto info = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT2 *>(
          pFeatureSupportData);

      if (FeatureSupportDataSize != sizeof(*info))
        return E_INVALIDARG;
      info->OutFormatSupport2 = 0;

      if (info->InFormat == DXGI_FORMAT_UNKNOWN) {
        info->OutFormatSupport2 |=
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX |
            D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
            D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE |
            D3D11_FORMAT_SUPPORT2_SHAREABLE;
        return S_OK;
      }

      MTL_DXGI_FORMAT_DESC metal_format;
      if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), info->InFormat,
                                    metal_format))) {
        return E_INVALIDARG;
      }
      auto Capability = GetMTLPixelFormatCapability(metal_format.PixelFormat);
      if (metal_format.BytesPerTexel == 12)
        return S_OK;

      // B8G8R8A8_UNORM is only read, which takes a shader resource view
      if (any_bit_set(Capability & FormatCapability::TextureBufferWrite)) {
        info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
        if (any_bit_set(Capability & FormatCapability::TextureBufferRead))
          info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD;
      }

      if (any_bit_set(Capability & FormatCapability::TextureBufferReadWrite)) {
        info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
                                   D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
      }

      if (any_bit_set(Capability & FormatCapability::Atomic)) {
        info->OutFormatSupport2 |=
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_COMPARE_STORE_OR_COMPARE_EXCHANGE |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_SIGNED_MIN_OR_MAX |
            D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_UNSIGNED_MIN_OR_MAX |
            D3D11_FORMAT_SUPPORT2_SHAREABLE;
      }

#ifndef DXMT_NO_PRIVATE_API
      if (any_bit_set(Capability & FormatCapability::Blend)) {
        /* UNCHECKED */
        info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP;
      }
#endif

      if (any_bit_set(Capability & FormatCapability::Sparse)) {
        info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_TILED;
      }

      return S_OK;
    }
    default:
      // For everything else, we can use the device feature struct
      // that we already initialized during device creation.
      return features_.GetFeatureData(Feature, FeatureSupportDataSize,
                                       pFeatureSupportData);
    }
  }

  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize,
                                           void *pData) override {
    return container_->GetPrivateData(guid, pDataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize,
                                           const void *pData) override {
    return container_->SetPrivateData(guid, DataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override {
    return container_->SetPrivateDataInterface(guid, pData);
  }

  D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override {
    return feature_level_;
  }

  UINT STDMETHODCALLTYPE GetCreationFlags() override { return feature_flags_ & 0x7fffffff; }

  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override {
    // unless we are deal with eGPU, this method should awalys return S_OK?
    return S_OK;
  }

  void STDMETHODCALLTYPE
  GetImmediateContext(ID3D11DeviceContext **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override {
    ERR("Not implemented");
    return E_NOTIMPL;
  }

  UINT STDMETHODCALLTYPE GetExceptionMode() override {
    ERR("Not implemented");
    return 0;
  }

  void STDMETHODCALLTYPE
  GetImmediateContext1(ID3D11DeviceContext1 **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext1(
      UINT ContextFlags,
      ID3D11DeviceContext1 **ppDeferredContext) override{
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    if (hr == S_OK)
      *ppDeferredContext = static_cast<ID3D11DeviceContext1 *>(ppDeferredContext3);
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
      CreateBlendState1(const D3D11_BLEND_DESC1 *pBlendStateDesc,
                        ID3D11BlendState1 **ppBlendState) override {
    return pipeline_cache_->AddBlendState(pBlendStateDesc,
                                          (IMTLD3D11BlendState **)ppBlendState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *pRasterizerDesc,
                         ID3D11RasterizerState1 **ppRasterizerState) override {
    InitReturnPtr(ppRasterizerState);
    if (!pRasterizerDesc)
      return E_INVALIDARG;

    ID3D11RasterizerState2 *pRasterizerState;
    D3D11_RASTERIZER_DESC2 desc;
    desc.FillMode = pRasterizerDesc->FillMode;
    desc.CullMode = pRasterizerDesc->CullMode;
    desc.FrontCounterClockwise = pRasterizerDesc->FrontCounterClockwise;
    desc.DepthBias = pRasterizerDesc->DepthBias;
    desc.DepthBiasClamp = pRasterizerDesc->DepthBiasClamp;
    desc.SlopeScaledDepthBias = pRasterizerDesc->SlopeScaledDepthBias;
    desc.DepthClipEnable = pRasterizerDesc->DepthClipEnable;
    desc.ScissorEnable = pRasterizerDesc->ScissorEnable;
    desc.MultisampleEnable = pRasterizerDesc->MultisampleEnable;
    desc.AntialiasedLineEnable = pRasterizerDesc->AntialiasedLineEnable;
    desc.ForcedSampleCount = pRasterizerDesc->ForcedSampleCount;
    desc.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    auto hr = CreateRasterizerState2(&desc, ppRasterizerState ? &pRasterizerState: nullptr);
    if (ppRasterizerState)
      *ppRasterizerState = pRasterizerState;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE CreateDeviceContextState(
      UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
      UINT SDKVersion, REFIID EmulatedInterface,
      D3D_FEATURE_LEVEL *pChosenFeatureLevel,
      ID3DDeviceContextState **ppContextState) override {
    InitReturnPtr(ppContextState);
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = D3D_FEATURE_LEVEL();

    if (!pFeatureLevels || !FeatureLevels)
      return E_INVALIDARG;

    // Windows chooses the first requested level the adapter supports
    D3D_FEATURE_LEVEL max_level = GetMaxFeatureLevel(GetMTLDevice());
    D3D_FEATURE_LEVEL chosen_level = D3D_FEATURE_LEVEL();
    for (UINT i = 0; i < FeatureLevels; i++) {
      if (pFeatureLevels[i] && pFeatureLevels[i] <= max_level) {
        chosen_level = pFeatureLevels[i];
        break;
      }
    }
    if (!chosen_level)
      return E_FAIL;

    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = chosen_level;

    if (ppContextState == nullptr) {
      return S_FALSE;
    }
    *ppContextState = ref(new MTLD3D11DeviceContextState(this));
    d3d10_exposed_ = true;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResource1(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override {
    return ImportSharedTextureFromNtHandle(this, hResource, ReturnedInterface, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResourceByName(LPCWSTR lpName, DWORD dwDesiredAccess, REFIID ReturnedInterface, void **ppResource)
      override {
    return ImportSharedTextureByName(this, lpName, dwDesiredAccess, ReturnedInterface, ppResource);
  }

  void STDMETHODCALLTYPE
  GetImmediateContext2(ID3D11DeviceContext2 **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE
  CreateDeferredContext2(UINT ContextFlags, ID3D11DeviceContext2 **ppDeferredContext) override {
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    if (hr == S_OK)
      *ppDeferredContext = static_cast<ID3D11DeviceContext2 *>(ppDeferredContext3);
    return hr;
  }

  void STDMETHODCALLTYPE GetResourceTiling(
      ID3D11Resource *resource, UINT *tile_count,
      D3D11_PACKED_MIP_DESC *mip_desc, D3D11_TILE_SHAPE *tile_shape,
      UINT *subresource_tiling_count, UINT first_subresource_tiling,
      D3D11_SUBRESOURCE_TILING *subresource_tiling) override{
    UNIMPLEMENTED("tiled resource: get resource tiling");
  }

  HRESULT STDMETHODCALLTYPE
  CheckMultisampleQualityLevels1(DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels) override {
    if (Flags) {
      ERR("CheckMultisampleQualityLevels1: unsupported flags ", Flags);
      return E_INVALIDARG;
    }
    if (!pNumQualityLevels)
      return E_INVALIDARG;
    *pNumQualityLevels = 0;
    // D3D11 has at most 32 samples
    if (SampleCount == 0 || SampleCount > D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT)
      return E_FAIL;
    MTL_DXGI_FORMAT_DESC desc;
    if (FAILED(MTLQueryDXGIFormat(GetMTLDevice(), Format, desc)) ||
        desc.PixelFormat == WMTPixelFormatInvalid) {
      return E_INVALIDARG;
    }

    // MSDN:
    // FEATURE_LEVEL_11_0 devices are required to support 4x MSAA for all render
    // target formats, and 8x MSAA for all render target formats except
    // R32G32B32A32 formats.

    // seems some pixel format doesn't support MSAA
    // https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf

    if ((SampleCount == 1 || SupportsMultisampling(desc)) && GetMTLDevice().supportsTextureSampleCount(SampleCount)) {
      *pNumQualityLevels = 1; // always 1: in metal there is no concept of
                              // Quality Level (so is it in vulkan iirc)
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture2D1(const D3D11_TEXTURE2D_DESC1 *pDesc,
                   const D3D11_SUBRESOURCE_DATA *pInitialData,
                   ID3D11Texture2D1 **ppTexture2D) override {
    InitReturnPtr(ppTexture2D);

    if (!pDesc)
      return E_INVALIDARG;

    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED))
      return E_INVALIDARG; // not supported yet

    if (!ValidateTextureUsage(pDesc, pInitialData))
      return E_INVALIDARG;

    // A DC draws only on single-sampled default textures with a B8G8R8A8
    // format
    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE) {
      if (pDesc->Usage != D3D11_USAGE_DEFAULT || pDesc->SampleDesc.Count > 1)
        return E_INVALIDARG;
      switch (pDesc->Format) {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        break;
      default:
        return E_INVALIDARG;
      }
    }

    if (!ppTexture2D)
      return CheckTextureDescription(this, pDesc);

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture2D(this, pDesc, pInitialData, ppTexture2D);
      case D3D11_USAGE_DYNAMIC: {
        if (pDesc->BindFlags & kGPUWriteBindFlags)
          return E_INVALIDARG;
        HRESULT hr = CreateDynamicLinearTexture2D(this, pDesc, pInitialData, ppTexture2D);
        if (SUCCEEDED(hr))
          return hr;
        return CreateDynamicTexture2D(this, pDesc, pInitialData, ppTexture2D);
      }
      case D3D11_USAGE_STAGING:
        if (pDesc->BindFlags != 0) {
          return E_INVALIDARG;
        }
        return CreateStagingTexture2D(this, pDesc, pInitialData, ppTexture2D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture3D1(const D3D11_TEXTURE3D_DESC1 *pDesc,
                   const D3D11_SUBRESOURCE_DATA *pInitialData,
                   ID3D11Texture3D1 **ppTexture3D) override {
    InitReturnPtr(ppTexture3D);

    if (!pDesc)
      return E_INVALIDARG;

    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED))
      return E_INVALIDARG; // not supported yet

    if (!ValidateTextureUsage(pDesc, pInitialData))
      return E_INVALIDARG;

    if (!ppTexture3D)
      return CheckTextureDescription(this, pDesc);

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture3D(this, pDesc, pInitialData, ppTexture3D);
      case D3D11_USAGE_DYNAMIC:
        if (pDesc->BindFlags & kGPUWriteBindFlags)
          return E_INVALIDARG;
        return CreateDynamicTexture3D(this, pDesc, pInitialData, ppTexture3D);
      case D3D11_USAGE_STAGING:
        if (pDesc->BindFlags != 0) {
          return E_INVALIDARG;
        }
        return CreateStagingTexture3D(this, pDesc, pInitialData, ppTexture3D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState2(const D3D11_RASTERIZER_DESC2 *pRasterizerDesc,
                         ID3D11RasterizerState2 **ppRasterizerState) override {
    return rasterizer_states_.CreateStateObject(
        pRasterizerDesc, (IMTLD3D11RasterizerState **)ppRasterizerState);
  }

  HRESULT STDMETHODCALLTYPE CreateShaderResourceView1(
      ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc,
      ID3D11ShaderResourceView1 **ppSRView) override {
    InitReturnPtr(ppSRView);

    if (!pResource || FAILED(ValidateViewDescription(pResource, pDesc)))
      return E_INVALIDARG;

    if (!ppSRView)
      return S_FALSE;

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateShaderResourceView(pDesc, ppSRView);
  }

  HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView1(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc,
      ID3D11UnorderedAccessView1 **ppUAView) override {
    InitReturnPtr(ppUAView);

    if (!pResource || FAILED(ValidateViewDescription(pResource, pDesc)))
      return E_INVALIDARG;

    if (!ppUAView)
      return S_FALSE;

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateUnorderedAccessView(pDesc, ppUAView);
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView1(
      ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc,
      ID3D11RenderTargetView1 **ppRTView) override {
    InitReturnPtr(ppRTView);

    if (!pResource || FAILED(ValidateViewDescription(pResource, pDesc)))
      return E_INVALIDARG;

    if (!ppRTView)
      return S_FALSE;

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateRenderTargetView(pDesc, ppRTView);
  }

  HRESULT STDMETHODCALLTYPE
  CreateQuery1(const D3D11_QUERY_DESC1 *pQueryDesc, ID3D11Query1 **ppQuery) override {
    InitReturnPtr(ppQuery);

    if (!pQueryDesc)
      return E_INVALIDARG;

    if (!ppQuery)
      return S_FALSE;

    switch (pQueryDesc->Query) {
    case D3D11_QUERY_EVENT:
      *ppQuery = ref(new MTLD3D11EventQueryImpl<BOOL>(this, pQueryDesc));
      return S_OK;
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE:
      return CreateOcclusionQuery(this, pQueryDesc, ppQuery);
    case D3D11_QUERY_TIMESTAMP:
      return CreateTimestampQuery(this, pQueryDesc, ppQuery);
    case D3D11_QUERY_TIMESTAMP_DISJOINT: {
      *ppQuery = ref(new MTLD3D11EventQueryImpl<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(this, pQueryDesc));
      return S_OK;
    }
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      *ppQuery = ref(new MTLD3D11DummyQuery<D3D11_QUERY_DATA_PIPELINE_STATISTICS>(this, pQueryDesc));
      return S_OK;
    }
    case D3D11_QUERY_SO_STATISTICS:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE:
    case D3D11_QUERY_SO_STATISTICS_STREAM0:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0:
    case D3D11_QUERY_SO_STATISTICS_STREAM1:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1:
    case D3D11_QUERY_SO_STATISTICS_STREAM2:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2:
    case D3D11_QUERY_SO_STATISTICS_STREAM3:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3:
      return CreateStreamOutputQuery(this, pQueryDesc, ppQuery);
    default:
      ERR("CreateQuery1: query type not implemented: ", pQueryDesc->Query);
      return E_NOTIMPL;
    }
  }

  void STDMETHODCALLTYPE
  GetImmediateContext3(ID3D11DeviceContext3 **ppImmediateContext) override{
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext3(
    UINT ContextFlags, ID3D11DeviceContext3 **ppDeferredContext) override {
    if (feature_flags_ & D3D11_CREATE_DEVICE_SINGLETHREADED)
      return DXGI_ERROR_INVALID_CALL;
    *ppDeferredContext = std::move(dxmt::CreateDeferredContext(this, ContextFlags));
    return S_OK;
  }

  void STDMETHODCALLTYPE
  WriteToSubresource(
      ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox, const void *pSrcData,
      UINT SrcRowPitch, UINT SrcDepthPitch
  ) override {
    UNIMPLEMENTED("map-on-default: write resource");
  }

  void STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstDepthPitch, ID3D11Resource *SrcResource, UINT SrcSubresource,
      const D3D11_BOX *pSrcBox
  ) override {
    UNIMPLEMENTED("map-on-default: read resource");
  }

  WMT::Device STDMETHODCALLTYPE GetMTLDevice() override {
    return container_->GetMTLDevice();
  }

  D3DKMT_HANDLE STDMETHODCALLTYPE GetLocalD3DKMT() override {
    return container_->GetLocalD3DKMT();
  }

  HRESULT
  CreateGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledGraphicsPipeline **ppPipeline) override {
    pipeline_cache_->GetGraphicsPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  HRESULT
  CreateComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc,
                        MTLCompiledComputePipeline **ppPipeline) override {
    pipeline_cache_->GetComputePipeline(pDesc, ppPipeline);
    return S_OK;
  };

  virtual HRESULT
  CreateGeometryPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledGeometryPipeline **ppPipeline) override {
    pipeline_cache_->GetGeometryPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  HRESULT
  CreateTessellationMeshPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledTessellationMeshPipeline **ppPipeline) override {
    pipeline_cache_->GetTessellationPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  Device &GetDXMTDevice() override { return device_; };

  void CreateCommandList(ID3D11CommandList** pCommandList) final {
    commandlist_pool_->CreateCommandList(pCommandList);
  };

  virtual void STDMETHODCALLTYPE SetShaderExtensionSlot(UINT Slot) final {
    // TODO
  };

  virtual FormatCapability
  GetMTLPixelFormatCapability(WMTPixelFormat Format) final {
    Format = ORIGINAL_FORMAT(Format);
    if (!format_inspector_.textureCapabilities.contains(Format))
      return FormatCapability(0);
    return format_inspector_.textureCapabilities.at(Format);
  };

  virtual IMTLD3D11DeviceContext *GetImmediateContextPrivate() final {
    return context_.get();
  };

  virtual unsigned int GetDirectXVersion() final {
    return feature_flags_ & 0x80000000 ? 10 : 11;
  };

  virtual HRESULT STDMETHODCALLTYPE RegisterDeviceRemovedEvent(HANDLE Event,
                                                               DWORD *pCookie) final {
    // no device to remove
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE UnregisterDeviceRemoved(DWORD Cookie) final {
    // just do nothing
  };

  virtual HRESULT STDMETHODCALLTYPE OpenSharedFence(HANDLE Handle, REFIID riid,
                                                    void **ppFence) final {
    return dxmt::OpenSharedFence(this, Handle, riid, ppFence);
  };

  virtual HRESULT STDMETHODCALLTYPE CreateFence(UINT64 InitialValue,
                                                D3D11_FENCE_FLAG Flags,
                                                REFIID riid, void **ppFence) final {
    if (feature_flags_ & D3D11_CREATE_DEVICE_VIDEO_SUPPORT)
      return E_FAIL;
    return dxmt::CreateFence(this, InitialValue, Flags, riid, ppFence);
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) override {
    return dxmt::CreateSwapChain(pFactory, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

private:
  MTLDXGIObject<IMTLDXGIDevice> *container_;
  D3D_FEATURE_LEVEL feature_level_;
  UINT feature_flags_;
  MTLD3D11Inspection features_;
  FormatCapabilityInspector format_inspector_;

  bool is_traced_;

  StateObjectCache<D3D11_SAMPLER_DESC, D3D11SamplerState> sampler_states_;
  StateObjectCache<D3D11_RASTERIZER_DESC2, IMTLD3D11RasterizerState> rasterizer_states_;
  StateObjectCache<D3D11_DEPTH_STENCIL_DESC, IMTLD3D11DepthStencilState> depthstencil_states_;

  std::unique_ptr<MTLD3D11CommandListPoolBase> commandlist_pool_;
  std::unique_ptr<MTLD3D11PipelineCacheBase> pipeline_cache_;

  Device& device_;
  /** ensure destructor called first */
  std::unique_ptr<MTLD3D11DeviceContextBase> context_;
  std::unique_ptr<MTLD3D10Device> d3d10_;
  /* A device answers for ID3D10Device only when D3D10CoreCreateDevice
     created it, or once it has created a context state */
  std::atomic<bool> d3d10_exposed_;
  D3D11Multithread d3dmt_;
};

/* IDXGIDevice1's maximum frame latency when not set, as on Windows */
constexpr UINT kDefaultFrameLatency = 3;

/**
 * \brief D3D11 device container
 *
 * Stores all the objects that contribute to the D3D11
 * device implementation, including the DXGI device.
 */
class MTLD3D11DXGIDevice final : public MTLDXGIObject<IMTLDXGIDevice> {
public:
  friend class MTLDXGIMetalLayerFactory;

  MTLD3D11DXGIDevice(std::unique_ptr<Device> &&device, IMTLDXGIAdapter *adapter,
                     D3D_FEATURE_LEVEL feature_level, UINT feature_flags)
      : adapter_(adapter), device(std::move(device)),
        cmd_queue_(this->device->queue()),
        d3d11_device_(this, adapter, feature_level, feature_flags,
                      *this->device.get()) {
    if (adapter_->GetLocalD3DKMT()) {
      D3DKMT_CREATEDEVICE create = {};
      create.hAdapter = adapter_->GetLocalD3DKMT();
      if (D3DKMTCreateDevice(&create))
        WARN("Failed to create D3DKMT device");
      else
        local_kmt_ = create.hDevice;
    }
  }

  ~MTLD3D11DXGIDevice() {
    // released resources go while the device is whole; from now on a
    // resource goes at its last release
    d3d11_device_.deferred_destruction->Destroy(true);
    if (local_kmt_) {
      D3DKMT_DESTROYDEVICE destroy = {};
      destroy.hDevice = local_kmt_;
      D3DKMTDestroyDevice(&destroy);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDevice) || riid == __uuidof(IDXGIDevice1) ||
        riid == __uuidof(IDXGIDevice2) || riid == __uuidof(IDXGIDevice3) ||
        riid == __uuidof(IMTLDXGIDevice)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) ||
        riid == __uuidof(ID3D11Device2) || riid == __uuidof(ID3D11Device3) ||
        riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5)) {
      *ppvObject = ref_and_cast<ID3D11Device>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1)) {
      if (!d3d11_device_.d3d10_exposed_)
        return E_NOINTERFACE;
      *ppvObject = ref_and_cast<ID3D10Device>(d3d11_device_.d3d10_.get());
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(IMTLD3D11DeviceExt)) {
      *ppvObject = ref_and_cast<IMTLD3D11DeviceExt>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(IMTLContractD3D11Device)) {
      *ppvObject = ref_and_cast<IMTLContractD3D11Device>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Multithread)) {
      *ppvObject = ref_and_cast<ID3D11Multithread>(&d3d11_device_.d3dmt_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Debug) || riid == __uuidof(ID3D11InfoQueue) || riid == __uuidof(IMTLD3D11ContextExt) ||
        riid == __uuidof(IMTLContractD3D11Context))
      return E_NOINTERFACE;

    if (riid == kRenderdocUUID || riid == kPixUUID || riid == kGpaUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(IMTLDXGIDevice), riid)) {
      WARN("D3D11Device: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override {
    return adapter_->QueryInterface(riid, ppParent);
  }

  HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter **pAdapter) override {
    if (pAdapter == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    *pAdapter = adapter_.ref();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateSurface(const DXGI_SURFACE_DESC *desc, UINT surface_count,
                DXGI_USAGE usage, const DXGI_SHARED_RESOURCE *shared_resource,
                IDXGISurface **surface) override{
    if (!desc || (surface_count && !surface))
      return E_INVALIDARG;

    for (UINT i = 0; i < surface_count; i++)
      surface[i] = nullptr;

    // Each surface is a 2D texture of one subresource
    D3D11_TEXTURE2D_DESC texture_desc = {};
    texture_desc.Width = desc->Width;
    texture_desc.Height = desc->Height;
    texture_desc.MipLevels = 1;
    texture_desc.ArraySize = 1;
    texture_desc.Format = desc->Format;
    texture_desc.SampleDesc = desc->SampleDesc;
    if (usage & DXGI_USAGE_RENDER_TARGET_OUTPUT)
      texture_desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (usage & DXGI_USAGE_SHADER_INPUT)
      texture_desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (usage & DXGI_USAGE_UNORDERED_ACCESS)
      texture_desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    switch (usage & DXGI_CPU_ACCESS_FIELD) {
    case DXGI_CPU_ACCESS_NONE:
      texture_desc.Usage = D3D11_USAGE_DEFAULT;
      break;
    case DXGI_CPU_ACCESS_DYNAMIC:
      texture_desc.Usage = D3D11_USAGE_DYNAMIC;
      texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      break;
    case DXGI_CPU_ACCESS_READ_WRITE:
    case DXGI_CPU_ACCESS_SCRATCH:
      texture_desc.Usage = D3D11_USAGE_STAGING;
      texture_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
      break;
    default:
      return E_INVALIDARG;
    }

    if (shared_resource)
      WARN("DXGIDevice::CreateSurface: Ignoring shared resource");

    for (UINT i = 0; i < surface_count; i++) {
      Com<ID3D11Texture2D> texture;
      HRESULT hr = d3d11_device_.CreateTexture2D(&texture_desc, nullptr, &texture);
      if (SUCCEEDED(hr))
        hr = texture->QueryInterface(IID_PPV_ARGS(&surface[i]));
      if (FAILED(hr)) {
        for (UINT j = 0; j < i; j++) {
          surface[j]->Release();
          surface[j] = nullptr;
        }
        return hr;
      }
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  QueryResourceResidency(IUnknown *const *ppResources, DXGI_RESIDENCY *pResidency, UINT ResourceCount) override {
    if (!ppResources || !pResidency)
      return E_INVALIDARG;

    // Basically in DXMT D3D11 implementation, all resources are assumed to be resident.
    for (uint32_t i = 0; i < ResourceCount; i++)
      pResidency[i] = DXGI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT Priority) override {
    if (Priority < -7 || Priority > 7)
      return E_INVALIDARG;

    WARN("SetGPUThreadPriority: Ignoring");
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT *pPriority) override {
    *pPriority = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override {
    // At most 16 frames, and 0 means the default of 3
    if (MaxLatency > DXGI_MAX_SWAP_CHAIN_BUFFERS)
      return DXGI_ERROR_INVALID_CALL;
    cmd_queue_.SetMaxLatency(MaxLatency ? MaxLatency : kDefaultFrameLatency);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *pMaxLatency) override {
    if (!pMaxLatency)
      return DXGI_ERROR_INVALID_CALL;
    *pMaxLatency = cmd_queue_.GetMaxLatency();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
      OfferResources(UINT NumResources, IDXGIResource *const *ppResources,
                     DXGI_OFFER_RESOURCE_PRIORITY Priority) override {
    // stub
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE ReclaimResources(UINT NumResources,
                                             IDXGIResource *const *ppResources,
                                             WINBOOL *pDiscarded) override {
    // stub
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE EnqueueSetEvent(HANDLE hEvent) override {
    return E_FAIL;
  }

  void STDMETHODCALLTYPE Trim() override { WARN("DXGIDevice3::Trim: no-op"); };

  WMT::Device STDMETHODCALLTYPE GetMTLDevice() override {
    return adapter_->GetMTLDevice();
  }

  HRESULT STDMETHODCALLTYPE CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
      IDXGISwapChain1 **ppSwapChain) override {

    return dxmt::CreateSwapChain(pFactory, &d3d11_device_, hWnd, pDesc, pFullscreenDesc,
                                 ppSwapChain);
  }

  D3DKMT_HANDLE STDMETHODCALLTYPE GetLocalD3DKMT() final { return local_kmt_; }

private:
  Com<IMTLDXGIAdapter> adapter_;
  D3DKMT_HANDLE local_kmt_ = 0;
  std::unique_ptr<Device> device;
  CommandQueue &cmd_queue_;
  MTLD3D11DeviceImpl d3d11_device_;
};

bool
DeferredDestruction::Defer(D3D11ResourceCommon *pResource) {
  std::lock_guard<dxmt::mutex> lock(mutex_);
  if (closed_)
    return false;
  deferred_.push_back(pResource);
  pending_.store(true, std::memory_order_release);
  return true;
}

void
DeferredDestruction::Destroy(bool Close) {
  if (!Close && !pending_.load(std::memory_order_acquire))
    return;
  std::vector<D3D11ResourceCommon *> deferred;
  {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    closed_ |= Close;
    pending_.store(false, std::memory_order_relaxed);
    deferred.swap(deferred_);
  }
  // outside the lock: a destructor can release another resource
  for (auto resource : deferred)
    resource->ReleasePrivate();
}

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device,
                                      IMTLDXGIAdapter *adapter,
                                      D3D_FEATURE_LEVEL feature_level,
                                      UINT feature_flags) {
  return Com<IMTLDXGIDevice>::transfer(new MTLD3D11DXGIDevice(
      std::move(device), adapter, feature_level, feature_flags));
};
} // namespace dxmt