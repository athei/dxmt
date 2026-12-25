#pragma once
#include "Metal.hpp"
#include "rc/util_rc_ptr.hpp"
#include <atomic>
#include <utility>

namespace dxmt {

class Sampler {
public:
  void incRef();
  void decRef();

  /* readonly */
  uint64_t metadata;
  WMT::Reference<WMT::SamplerState> sampler_state;
  WMT::Reference<WMT::SamplerState> sampler_state_cube;
  uint64_t sampler_state_handle;
  uint64_t sampler_state_cube_handle;

  static Rc<Sampler> createSampler(WMT::Device device, const WMTSamplerInfo &info, float lod_bias);
  /* The same sampler and cube sampler without an upper LOD limit, which a texture's MinLOD clamp above that limit
     needs. Only the encoding thread may call it. */
  std::pair<uint64_t, uint64_t> unlimitedHandles(WMT::Device device);
  /* What a shader reads beside the sampler, see SM50_SAMPLER_LOD_BITS */
  static uint64_t encodeMetadata(const WMTSamplerInfo &info, float lod_bias);

private:
  WMTSamplerInfo info_;
  WMTSamplerInfo cube_info_;
  WMT::Reference<WMT::SamplerState> unlimited_;
  WMT::Reference<WMT::SamplerState> unlimited_cube_;
  std::pair<uint64_t, uint64_t> unlimited_handles_;
  std::atomic<uint32_t> refcount_ = {0u};
};

} // namespace dxmt