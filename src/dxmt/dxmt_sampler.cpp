#include "dxmt_sampler.hpp"
#include "airconv_public.h"
#include "winemetal.h"
#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>

namespace dxmt {

constexpr float kLODStep = SM50_SAMPLER_LOD_STEP;

/* Of two mips equally near, Metal's nearest mip filter takes the lower one and Direct3D's the upper one (D3D11.3
   7.18.10). One step more gives that one. A bias ends magnification earlier too, so the filters have to be the same, and
   it makes an anisotropic sample slower. */
static bool
RoundsMipsUp(const WMTSamplerInfo &info) {
  return info.mip_filter == WMTSamplerMipFilterNearest && info.min_filter == info.mag_filter && info.max_anisotroy <= 1;
}

/* The clamps apply after the bias, so one halfway between two mips needs the step as well. */
static float
RoundClampUp(float lod) {
  if (!(lod > 0.0f && lod < 16.0f))
    return lod;
  const float steps = std::floor(lod / kLODStep);
  return std::fmod(steps * kLODStep, 1.0f) == 0.5f ? (steps + 1) * kLODStep : lod;
}

uint64_t
Sampler::encodeMetadata(const WMTSamplerInfo &info, float lod_bias) {
  auto encode = [](float lod) {
    const float one = 1u << SM50_SAMPLER_LOD_FRACTION_BITS;
    return uint32_t(std::fmin(std::fmax(lod, 0.0f) * one, float((1u << SM50_SAMPLER_LOD_BITS) - 1)));
  };
  uint32_t high = encode(info.lod_min_clamp) | encode(info.lod_max_clamp) << SM50_SAMPLER_LOD_BITS;
  if (info.mip_filter == WMTSamplerMipFilterNearest)
    high |= SM50_SAMPLER_NEAREST_MIP;
  if (RoundsMipsUp(info)) {
    // Metal's bias stays below 16
    lod_bias = std::min(lod_bias + kLODStep, 15.99f);
    high |= SM50_SAMPLER_BIAS_HAS_STEP;
  }
  return uint64_t(high) << 32 | std::bit_cast<uint32_t>(lod_bias);
}

void
Sampler::incRef() {
  refcount_.fetch_add(1u, std::memory_order_acquire);
};

void
Sampler::decRef() {
  if (refcount_.fetch_sub(1u, std::memory_order_release) == 1u)
    delete this;
};

Rc<Sampler>
Sampler::createSampler(WMT::Device device, const WMTSamplerInfo &info, float lod_bias) {
  Rc<Sampler> ret = new Sampler();
  ret->info_ = info;
  // D3D11.3 7.18.11: MinLOD takes precedence over a lower MaxLOD, in Metal the upper clamp does
  ret->info_.lod_max_clamp = std::max(info.lod_min_clamp, info.lod_max_clamp);
  if (RoundsMipsUp(info)) {
    ret->info_.lod_min_clamp = RoundClampUp(ret->info_.lod_min_clamp);
    ret->info_.lod_max_clamp = RoundClampUp(ret->info_.lod_max_clamp);
  }

  ret->sampler_state = device.newSamplerState(ret->info_);
  if (!ret->sampler_state) {
    return nullptr;
  }
  ret->sampler_state_handle = ret->info_.gpu_resource_id;

  auto &cube_sampler_info = ret->cube_info_;
  cube_sampler_info = ret->info_;
  // it's probably still wrong, but the best result we can get
  if (cube_sampler_info.min_filter == WMTSamplerMinMagFilterLinear &&
      cube_sampler_info.mag_filter == WMTSamplerMinMagFilterLinear) {
    cube_sampler_info.s_address_mode = WMTSamplerAddressModeClampToBorderColor;
    cube_sampler_info.t_address_mode = WMTSamplerAddressModeClampToBorderColor;
    cube_sampler_info.r_address_mode = WMTSamplerAddressModeClampToBorderColor;
  } else {
    cube_sampler_info.s_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.t_address_mode = WMTSamplerAddressModeClampToEdge;
    cube_sampler_info.r_address_mode = WMTSamplerAddressModeClampToEdge;
  }
  ret->sampler_state_cube = device.newSamplerState(cube_sampler_info);
  if (!ret->sampler_state_cube) {
    return nullptr;
  }
  ret->sampler_state_cube_handle = cube_sampler_info.gpu_resource_id;
  ret->metadata = encodeMetadata(info, lod_bias);

  return ret;
};

std::pair<uint64_t, uint64_t>
Sampler::unlimitedHandles(WMT::Device device) {
  if (info_.lod_max_clamp >= SM50_MINLOD_CLAMPED_OFF)
    return {sampler_state_handle, sampler_state_cube_handle};
  if (!unlimited_) {
    auto create = [&](WMTSamplerInfo info, WMT::Reference<WMT::SamplerState> &sampler, uint64_t handle) {
      info.lod_max_clamp = FLT_MAX;
      sampler = device.newSamplerState(info);
      return sampler ? info.gpu_resource_id : handle;
    };
    unlimited_handles_.first = create(info_, unlimited_, sampler_state_handle);
    unlimited_handles_.second = create(cube_info_, unlimited_cube_, sampler_state_cube_handle);
  }
  return unlimited_handles_;
}

} // namespace dxmt
