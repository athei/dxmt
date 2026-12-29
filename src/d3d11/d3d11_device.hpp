#pragma once

#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d11_3.h"
#include "d3d11_multithread.hpp"
#include "dxgi_interfaces.h"
#include "dxmt_device.hpp"
#include "dxmt_format.hpp"
#include "rc/util_rc.hpp"
#include "rc/util_rc_ptr.hpp"
#include "thread.hpp"
#include <atomic>
#include <vector>

struct MTL_GRAPHICS_PIPELINE_DESC;
struct MTL_COMPUTE_PIPELINE_DESC;

DEFINE_COM_INTERFACE("3a3f085a-d0fe-4324-b0ae-fe04de18571c",
                     IMTLD3D11DeviceContext)
    : public ID3D11DeviceContext4 {
  virtual void WaitUntilGPUIdle() = 0;
  virtual void PrepareFlush() = 0;
  virtual void Commit() = 0;
  virtual void SOGetTargetsWithOffsets(UINT NumBuffers, REFIID riid, void ** ppSOTargets, UINT *pOffsets) = 0;
  virtual HRESULT AcquireSync(ID3D11Resource *pResource, UINT64 Key, DWORD dwMilliseconds) = 0;
  virtual HRESULT ReleaseSync(ID3D11Resource *pResource, UINT64 Key) = 0;
};

namespace dxmt {

class MTLCompiledGraphicsPipeline;
class MTLCompiledComputePipeline;
class MTLCompiledGeometryPipeline;
class MTLCompiledTessellationMeshPipeline;
struct D3D11ResourceCommon;

/* "Direct3D 11 defers the destruction of objects [...] By calling Flush, you
   destroy any objects whose destruction was deferred"
   (ID3D11DeviceContext::Flush): a resource nothing holds any more is kept
   here, with one private reference, until the immediate context next commits
   its work. The device and each of its resources hold this list, so a
   resource released after the device's last reference still finds it. */
class DeferredDestruction : public RcObject {
public:
  /* Returns false once the device goes: the caller destroys the resource at
     once */
  bool Defer(D3D11ResourceCommon *pResource);
  /* Releases what Defer kept; with Close, the device goes and keeps nothing
     more */
  void Destroy(bool Close = false);

private:
  dxmt::mutex mutex_;
  std::vector<D3D11ResourceCommon *> deferred_; // under mutex_
  bool closed_ = false;                         // under mutex_
  std::atomic<bool> pending_ = false;
};

class MTLD3D11Device : public ID3D11Device5 {
public:

  virtual WMT::Device STDMETHODCALLTYPE GetMTLDevice() = 0;

  virtual D3DKMT_HANDLE STDMETHODCALLTYPE GetLocalD3DKMT() = 0;

  /* ID3D10Device::CreateGeometryShaderWithStreamOutput, which rasterizes
     stream 0 */
  virtual HRESULT CreateGeometryShaderWithStreamOutputD3D10(
      const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration,
      UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, ID3D11GeometryShader **ppGeometryShader
  ) = 0;

  virtual HRESULT CreateGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                         MTLCompiledGraphicsPipeline *
                                             *ppPipeline) = 0;

  virtual HRESULT CreateComputePipeline(MTL_COMPUTE_PIPELINE_DESC * pDesc,
                                        MTLCompiledComputePipeline *
                                            *ppPipeline) = 0;

  virtual HRESULT CreateGeometryPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                             MTLCompiledGeometryPipeline *
                                                 *ppPipeline) = 0;

  virtual HRESULT CreateTessellationMeshPipeline(MTL_GRAPHICS_PIPELINE_DESC * pDesc,
                                             MTLCompiledTessellationMeshPipeline *
                                                 *ppPipeline) = 0;

  virtual bool IsTraced() = 0;

  virtual Device& GetDXMTDevice() = 0;

  virtual void CreateCommandList(ID3D11CommandList** pCommandList) = 0;

  virtual FormatCapability GetMTLPixelFormatCapability(WMTPixelFormat Format) = 0;

  virtual IMTLD3D11DeviceContext *GetImmediateContextPrivate() = 0;

  virtual unsigned int GetDirectXVersion() = 0;

  d3d11_device_mutex mutex;

  /* Whether any resource of this device has shared_unkeyed_ */
  std::atomic<bool> shares_unkeyed = false;

  /* Whether any resource of this device has lod_clamp_, or a shader a clamp
     of its own */
  std::atomic<bool> clamps_lod = false;

  /* Whether any resource of this device has lod_clamped_, or a shader a
     clamp of its own */
  std::atomic<bool> lod_clamped = false;

  /* The released resources of this device that wait for the immediate
     context's next commit */
  const Rc<DeferredDestruction> deferred_destruction = new DeferredDestruction();
};

D3D_FEATURE_LEVEL GetMaxFeatureLevel(WMT::Device Device);

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device,
                                      IMTLDXGIAdapter *pAdapter,
                                      D3D_FEATURE_LEVEL FeatureLevel,
                                      UINT Flags);
} // namespace dxmt