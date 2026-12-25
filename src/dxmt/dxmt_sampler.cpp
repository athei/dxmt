#include "dxmt_sampler.hpp"
#include "winemetal.h"
#include <algorithm>
#include <cmath>

namespace dxmt {

/* The GPU keeps a LOD in steps of this size. */
constexpr float kLODStep = 1.0f / 64;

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
  if (RoundsMipsUp(info)) {
    // Metal's bias stays below 16
    lod_bias = std::min(lod_bias + kLODStep, 15.99f);
    ret->info_.lod_min_clamp = RoundClampUp(info.lod_min_clamp);
    ret->info_.lod_max_clamp = RoundClampUp(info.lod_max_clamp);
  }

  ret->sampler_state = device.newSamplerState(ret->info_);
  if (!ret->sampler_state) {
    return nullptr;
  }
  ret->sampler_state_handle = ret->info_.gpu_resource_id;

  WMTSamplerInfo cube_sampler_info = ret->info_;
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
  ret->lod_bias = lod_bias;

  return ret;
};

} // namespace dxmt
