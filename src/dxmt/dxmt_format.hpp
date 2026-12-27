#pragma once

#include "Metal.hpp"
#include <array>
#include <map>

namespace dxmt {
enum class FormatCapability : int {
  None = 0,
  Atomic = 0x1,
  Filter = 0x2,
  Write = 0x4,
  Color = 0x8,
  Blend = 0x10,
  MSAA = 0x20,
  Sparse = 0x40,
  Resolve = 0x80,
  DepthStencil = 0x100,
  TextureBufferRead = 0x200,
  TextureBufferWrite = 0x400,
  TextureBufferReadWrite = 0x800
};

class FormatCapabilityInspector {
public:
  std::map<WMTPixelFormat, FormatCapability> textureCapabilities{};
  void Inspect(WMT::Device device);
};

WMTPixelFormat Forget_sRGB(WMTPixelFormat format);
WMTPixelFormat Recall_sRGB(WMTPixelFormat format);

inline bool
Is_sRGBVariant(WMTPixelFormat format) {
  return Forget_sRGB(format) != format;
}

bool IsBlockCompressionFormat(WMTPixelFormat format);

/* Two texels share their red and blue. Metal has them for single 2D images only */
inline bool
IsSubsampledFormat(WMTPixelFormat format) {
  return format == WMTPixelFormatGBGR422 || format == WMTPixelFormatBGRG422;
}

uint32_t DepthStencilPlanarFlags(WMTPixelFormat format);

enum MTL_DXGI_FORMAT_FLAG {
  MTL_DXGI_FORMAT_TYPELESS = 1,
  MTL_DXGI_FORMAT_BC = 2,
  MTL_DXGI_FORMAT_BACKBUFFER = 4,
  MTL_DXGI_FORMAT_DEPTH_PLANER = 16,
  MTL_DXGI_FORMAT_STENCIL_PLANER = 32,
  MTL_DXGI_FORMAT_EMULATED_D24 = 256,
  MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL = 512,
};

struct MTL_DXGI_FORMAT_DESC {
  WMTPixelFormat PixelFormat;
  WMTAttributeFormat AttributeFormat;
  union {
    uint32_t BytesPerTexel;
    uint32_t BlockSize;
  };
  uint16_t PlanarCount;
  uint16_t Flag;
};

/* The R32G32B32 formats. Metal has no texture format of 96 bits: their pixel
   format is that of one component, which buffer views read three times */
inline bool
IsBufferOnlyFormat(const MTL_DXGI_FORMAT_DESC &format) {
  return format.BytesPerTexel == 12;
}

/* By the format tables of Direct3D 11 */
inline bool
SupportsMultisampling(const MTL_DXGI_FORMAT_DESC &format) {
  return !(format.Flag & MTL_DXGI_FORMAT_BC) && !IsSubsampledFormat(format.PixelFormat) &&
         !IsBufferOnlyFormat(format) && format.PixelFormat != WMTPixelFormatRGB9E5Float;
}

int32_t MTLQueryDXGIFormat(WMT::Device device, uint32_t format, MTL_DXGI_FORMAT_DESC &description);

uint32_t MTLGetTexelSize(WMTPixelFormat format);

WMTPixelFormat MTLGetUnsignedIntegerFormat(WMTPixelFormat format);

/* What a format stores when each of its channels takes the lower bits of an integer, by the kind of its channels:
   Float is the value to write for normalized and floating point channels, Uint and Sint the bits for integer ones,
   with the sign of the channel extended for Sint */
struct FormatBits {
  enum class Kind { Unsupported, Float, Uint, Sint } kind;
  std::array<float, 4> f32;
  std::array<uint32_t, 4> u32;
};

FormatBits MTLGetFormatBits(WMTPixelFormat format, const std::array<uint32_t, 4> &value);

/* What a clear with `color` stores in a format. An integer format takes the integers in its range next to the color,
   towards 0, and 0 for a NaN (D3D11.3 5.2.3.3), another one the color, which Metal converts */
FormatBits MTLGetColorBits(WMTPixelFormat format, const std::array<float, 4> &color);

bool IsUnorm8RenderTargetFormat(WMTPixelFormat format);

bool IsIntegerFormat(WMTPixelFormat format);

void SanitizeRTVClearColor(WMTPixelFormat format, WMTClearColor &color);

} // namespace dxmt