#include "stddef.h"
#include "stdint.h"
#include "stdbool.h"

#ifndef __AIRCONV_H
#define __AIRCONV_H

#define AIRCONV_VERSION 33

#ifdef __cplusplus
#include <string>

enum class SM50BindingType : uint32_t {
  ConstantBuffer,
  Sampler,
  SRV,
  UAV,
};
#else
typedef uint32_t SM50BindingType;
#endif

enum SM50_BINDING_INDEX: uint32_t {
  SM50_BINDING_INDEX_CONSTANT_BUFFER = 0,
  SM50_BINDING_INDEX_ARGUMENT_TABLE = 1,
  SM50_BINDING_INDEX_VERTEX_BUFFER = 2,
  SM50_BINDING_INDEX_INDEX_BUFFER = 3,
  SM50_BINDING_INDEX_DRAW_ARGUMENTS = 4,
  SM50_BINDING_INDEX_INDIRECT_ARGUMENTS = 4,
  SM50_BINDING_INDEX_STREAM_OUTPUT0 = 5,
  /* For multiple stages in the same shader function */
  SM50_BINDING_INDEX_CONSTANT_BUFFER2 = 6,
  SM50_BINDING_INDEX_ARGUMENT_TABLE2 = 7,
  /* float4 (constant bias, slope scale, clamp, unused) of the pixel shader depth bias */
  SM50_BINDING_INDEX_DEPTH_BIAS = 8,
  /* uint of the object function of an indexed triangle strip through a
     geometry shader: the scratch buffer of STRIP_CUTS_TASK in
     src/dxmt/dxmt_context.hpp, the carried blocks and the last cut before
     each block */
  SM50_BINDING_INDEX_STRIP_CUTS = 9,

  SM50_BINDING_INDEX_ROOT_ARGUMENTS = 0,
  SM50_BINDING_INDEX_STATIC_SAMPLERS = 1,
};

/* The metadata of a typed buffer view is its first texel and, in the high half,
   its element count. Metal has no 96-bit pixel format, so a view in an
   R32G32B32 format is one of R32 texels, three to an element, which this bit
   of the count says. A view has at most 2^27 elements. */
#define SM50_TYPED_BUFFER_RGB32 (1u << 31)

/* The metadata of a sampler is its MipLODBias as a float and, in the high half,
   its MinLOD and MaxLOD as unsigned numbers with SM50_SAMPLER_LOD_FRACTION_BITS
   and two flags: the bias has SM50_SAMPLER_LOD_STEP added, which is not the
   application's, and the sampler reads the nearest mip. */
#define SM50_SAMPLER_LOD_BITS 15
#define SM50_SAMPLER_LOD_FRACTION_BITS 10
#define SM50_SAMPLER_BIAS_HAS_STEP (1u << 31)
#define SM50_SAMPLER_NEAREST_MIP (1u << 30)
/* The GPU keeps a LOD in steps of this size. */
#define SM50_SAMPLER_LOD_STEP (1.0f / 64)

enum MTL_SM50_SHADER_ARGUMENT_FLAG : uint32_t {
  MTL_SM50_SHADER_ARGUMENT_BUFFER = 1 << 0,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE = 1 << 1,
  MTL_SM50_SHADER_ARGUMENT_ELEMENT_WIDTH = 1 << 2,
  MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER = 1 << 3,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE_MINLOD_CLAMP = 1 << 4,
  MTL_SM50_SHADER_ARGUMENT_TBUFFER_OFFSET = 1 << 5,
  MTL_SM50_SHADER_ARGUMENT_TEXTURE_ARRAY = 1 << 6,
  MTL_SM50_SHADER_ARGUMENT_READ_ACCESS = 1 << 10,
  MTL_SM50_SHADER_ARGUMENT_WRITE_ACCESS = 1 << 11,
};

struct MTL_SM50_SHADER_ARGUMENT {
  SM50BindingType Type;
  /**
  bind point of it's corresponding resource space
  constant buffer:    cb1 -> 1
  srv:                t10 -> 10
  uav:                u0  -> 0
  sampler:            s2  -> 2
  */
  uint32_t SM50BindingSlot;
  enum MTL_SM50_SHADER_ARGUMENT_FLAG Flags;
  uint32_t StructurePtrOffset;
};

enum MTL_TESSELLATOR_OUTPUT_PRIMITIVE {
  MTL_TESSELLATOR_OUTPUT_POINT = 1,
  MTL_TESSELLATOR_OUTPUT_LINE = 2,
  MTL_TESSELLATOR_OUTPUT_TRIANGLE_CW = 3,
  MTL_TESSELLATOR_TRIANGLE_CCW = 4
};

struct MTL_TESSELLATOR_REFLECTION {
  uint32_t Partition;
  float MaxFactor;
  enum MTL_TESSELLATOR_OUTPUT_PRIMITIVE OutputPrimitive;
};

struct MTL_GEOMETRY_SHADER_PASS_THROUGH {
  uint8_t RenderTargetArrayIndexReg;
  uint8_t RenderTargetArrayIndexComponent;
  uint8_t ViewportArrayIndexReg;
  uint8_t ViewportArrayIndexComponent;
};

struct MTL_GEOMETRY_SHADER_REFLECTION {
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t GSPassThrough;
  };
  uint32_t Primitive;
  uint32_t OutputTopology;
  uint32_t InstanceCount;
};

struct MTL_POST_TESSELLATOR_REFLECTION {
  uint32_t MaxPotentialTessFactor;
};

struct MTL_PIXEL_SHADER_REFLECTION {
  uint32_t ValidRenderTargets;
  uint32_t HasCoverageOutput;
  uint32_t HasDepthOutput : 1;
  uint32_t EarlyFragmentTests : 1;
  uint32_t HasDiscard : 1;
  /* It uses SM50_SHADER_PSO_PIXEL_SHADER_DATA::raster_sample_count */
  uint32_t HasCentroidPosition : 1;
};

/* Which elements a pixel shader accesses through a UAV, as far as that tells whether draws can meet at one */
struct MTL_SM50_UAV_ADDRESS {
  /* 1 + the atomic operation if all accesses are the same one, its result is not used, and its order does not matter */
  uint32_t Operation : 8;
  /* The accesses are at slots the invocation got from the view's counter, which the shader does not decrement. */
  uint32_t CounterSlot : 1;
  /* The accesses are at the texel at SV_Position.xy, or in a buffer at the Step elements from y * Row + x * Step on. Both
     are bytes for a raw buffer. Row is multiplied by a constant if RowConstant is not 0 but 1 + (slot << 16 |
     register << 2 | component). A Row smaller than a row of the target's pixels makes pixels share elements. */
  uint32_t OwnPixel : 1;
  uint32_t Step;
  uint32_t Row;
  uint32_t RowConstant;
};

struct MTL_SHADER_REFLECTION {
  uint32_t ConstanttBufferTableBindIndex;
  uint32_t ArgumentBufferBindIndex;
  uint32_t NumConstantBuffers;
  uint32_t NumArguments;
  union {
    uint32_t ThreadgroupSize[3];
    struct MTL_TESSELLATOR_REFLECTION Tessellator;
    struct MTL_GEOMETRY_SHADER_REFLECTION GeometryShader;
    struct MTL_POST_TESSELLATOR_REFLECTION PostTessellator;
    /**
    \deprecated for compatibility, use PixelShader.ValidRenderTargets instead
     */
    uint32_t PSValidRenderTargets;
    struct MTL_PIXEL_SHADER_REFLECTION PixelShader;
  };
  uint16_t ConstantBufferSlotMask;
  uint16_t SamplerSlotMask;
  uint64_t UAVSlotMask;
  /* Of UAVSlotMask, those whose data the shader loads, uses in atomics, and
     stores. A rasterizer ordered view is in UAVStoreMask only, as its raster
     order group orders what it reads. */
  uint64_t UAVLoadMask;
  uint64_t UAVAtomicMask;
  uint64_t UAVStoreMask;
  /* Those of a texture or typed buffer that the shader stores to */
  uint64_t UAVTypedStoreMask;
  /* Of a pixel shader, for the first UAVs of UAVSlotMask */
  struct MTL_SM50_UAV_ADDRESS UAVAddresses[8];
  uint64_t SRVSlotMaskHi;
  uint64_t SRVSlotMaskLo;
  uint32_t NumOutputElement;
  uint32_t ThreadsPerPatch;
  uint32_t ArgumentTableQwords;
  /* Whether the shader passes a MinLOD clamp to a sample, which needs SM50_SHADER_FLAG_MINLOD_CLAMP if it can be
     above the sampler's MaxLOD */
  uint32_t HasMinLODClamp;
};

#if defined(__LP64__) || defined(_WIN64)
typedef void *sm50_ptr64_t;
#else
typedef struct sm50_ptr64_t {
  uint64_t impl;

#ifdef __cplusplus
  sm50_ptr64_t() {
    impl = 0;
  }

  sm50_ptr64_t(void * ptr) {
    impl = (uint64_t)ptr;
  }

  sm50_ptr64_t(uint64_t v) {
    impl = v;
  }

  operator uint64_t () const {
    return impl;
  }
#endif

} sm50_ptr64_t;
#endif

typedef sm50_ptr64_t sm50_shader_t;
typedef sm50_ptr64_t sm50_bitcode_t;
typedef sm50_ptr64_t sm50_error_t;

#ifdef _WIN32
#ifdef WIN_EXPORT
#define AIRCONV_API __declspec(dllexport)
#else
#define AIRCONV_API __declspec(dllimport)
#endif
#else
#define AIRCONV_API __attribute__((sysv_abi))
#endif

struct SM50_COMPILED_BITCODE {
  sm50_ptr64_t Data;
  uint64_t Size;
};

#ifdef __cplusplus

inline uint32_t
GetArgumentIndex(SM50BindingType Type, uint32_t SM50BindingSlot) {
  switch (Type) {
  case SM50BindingType::ConstantBuffer:
    return SM50BindingSlot;
  case SM50BindingType::Sampler:
    return SM50BindingSlot + 32;
  case SM50BindingType::SRV:
    return SM50BindingSlot * 3 + 128;
  case SM50BindingType::UAV:
    return SM50BindingSlot * 3 + 512;
  }
};

inline uint32_t GetArgumentIndex(struct MTL_SM50_SHADER_ARGUMENT &Argument) {
  return GetArgumentIndex(Argument.Type, Argument.SM50BindingSlot);
};

extern "C" {
#endif

enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE {
  SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT = 1,
  SM50_SHADER_COMMON = 2,
  SM50_SHADER_PSO_PIXEL_SHADER = 3,
  SM50_SHADER_IA_INPUT_LAYOUT = 4,
  SM50_SHADER_GS_PASS_THROUGH = 5,
  SM50_SHADER_PSO_GEOMETRY_SHADER = 6,
  SM50_SHADER_PSO_TESSELLATOR = 7,
  SM50_SHADER_ROOT_SIGNATURE = 8,
  SM50_SHADER_ROOT_SIGNATURE2 = 9,
  SM50_SHADER_EMULATE_GEOMETRY_STREAM_OUTPUT = 10,
  SM50_SHADER_ARGUMENT_TYPE_MAX = 0xffffffff,
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_STREAM_OUTPUT_ELEMENT {
  uint32_t reg_id;
  uint32_t component;
  uint32_t output_slot;
  uint32_t offset;
};

/* How the emulated stream output expands a draw to a list of primitives: the
   draw runs once per output vertex, and the vertex function takes the element
   of the draw that the topology puts there */
enum SM50_STREAM_OUTPUT_TOPOLOGY {
  SM50_STREAM_OUTPUT_TOPOLOGY_LIST = 0,
  SM50_STREAM_OUTPUT_TOPOLOGY_LINE_STRIP = 1,
  SM50_STREAM_OUTPUT_TOPOLOGY_TRIANGLE_STRIP = 2,
  SM50_STREAM_OUTPUT_TOPOLOGY_LINE_LIST_ADJ = 3,
  SM50_STREAM_OUTPUT_TOPOLOGY_LINE_STRIP_ADJ = 4,
  SM50_STREAM_OUTPUT_TOPOLOGY_TRIANGLE_LIST_ADJ = 5,
  SM50_STREAM_OUTPUT_TOPOLOGY_TRIANGLE_STRIP_ADJ = 6,
};

struct SM50_SHADER_EMULATE_VERTEX_STREAM_OUTPUT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_output_slots;
  uint32_t num_elements;
  uint32_t strides[4];
  struct SM50_STREAM_OUTPUT_ELEMENT *elements;
  /* enum SM50_STREAM_OUTPUT_TOPOLOGY */
  uint32_t topology;
  /* the function also returns its outputs, for the rasterized stream */
  uint32_t rasterized;
};

/* A geometry shader that streams out runs twice in the geometry pipeline:
   the mesh function counts the primitives each of its threadgroups emits,
   and then writes them at the positions a function between the two passes
   adds the counts up to. Both read a dxmt_geometry_stream_output at
   SM50_BINDING_INDEX_STREAM_OUTPUT0. */
enum SM50_GEOMETRY_STREAM_OUTPUT_PASS {
  SM50_GEOMETRY_STREAM_OUTPUT_COUNT = 0,
  SM50_GEOMETRY_STREAM_OUTPUT_WRITE = 1,
};

/* Given to the object function of such a pipeline too, which then passes the
   number of its threadgroups to the mesh function, and in the count pass
   leaves out the vertex shader's UAV stores and atomics */
struct SM50_SHADER_EMULATE_GEOMETRY_STREAM_OUTPUT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  /* enum SM50_GEOMETRY_STREAM_OUTPUT_PASS */
  uint32_t pass;
  uint32_t num_elements;
  uint32_t strides[4];
  struct SM50_STREAM_OUTPUT_ELEMENT *elements;
  /* the write pass also builds the mesh of rasterized_stream */
  uint32_t rasterized;
  uint32_t rasterized_stream;
  /* the streams the declaration writes, from 0 on, and the stream of each
     slot it writes */
  uint32_t streams;
  uint32_t slot_streams[4];
};

enum SM50_SHADER_METAL_VERSION {
  SM50_SHADER_METAL_310 = 310,
  SM50_SHADER_METAL_320 = 320,
  SM50_SHADER_METAL_MAX = 0xffffffff,
};

enum SM50_SHADER_FLAG {
  SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO = 1 << 0,
  SM50_SHADER_FLAG_DEFUSE_FMA = 1 << 1,
  /** the shader reads textures with a MinLOD clamp in their metadata, or passes
      one to a sample. Without it loads, gathers and explicit LODs ignore the
      clamp, and the sampler's MaxLOD wins over it. Its argument table has
      two more handles for each sampler, in the order of their slots, behind
      the ArgumentTableQwords: the sampler and the cube sampler without an
      upper LOD limit */
  SM50_SHADER_FLAG_MINLOD_CLAMP = 1 << 2,
};

/** The MinLOD clamp in the metadata of a view whose mips are all clamped off, above that of every other view */
#define SM50_MINLOD_CLAMPED_OFF 16.0f

struct SM50_SHADER_COMMON_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_METAL_VERSION metal_version;
  enum SM50_SHADER_FLAG flags;
};

/** The depth bias a pixel shader adds, and what the written depth promises */
enum SM50_SHADER_DEPTH_BIAS {
  SM50_SHADER_DEPTH_BIAS_NONE = 0,
  /** the bias can have either sign: depth(any) */
  SM50_SHADER_DEPTH_BIAS_ANY = 1,
  /** the bias is never negative: depth(greater) */
  SM50_SHADER_DEPTH_BIAS_GREATER = 2,
  /** the bias is never positive: depth(less) */
  SM50_SHADER_DEPTH_BIAS_LESS = 3,
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  /** the samples that the shader writes targets and UAVs for */
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  /** enum SM50_SHADER_DEPTH_BIAS: write the depth with the bias at
      SM50_BINDING_INDEX_DEPTH_BIAS added */
  uint8_t depth_bias;
  /** the pipeline has more than one sample: a shader that runs per pixel writes
      its UAVs once for the pixel, not once for each covered sample */
  bool multisampled;
  /** a shader that forces early tests runs without them, since Metal drops its
      texture writes with more than one sample. Only for a pipeline without a
      depth or stencil test that takes no sample away after the shader ran */
  bool no_early_tests;
  /** the samples of SV_Coverage if the pipeline has fewer, or else 0 */
  uint8_t raster_sample_count;
  /** the UAV slots to store to with atomics: Metal keeps an atomic store where it
      drops a texture write. Only for R32Uint and R32Sint views with atomic
      usage */
  uint64_t atomic_store_mask;
  uint32_t unorm_output_reg_mask;
  /** MTLPixelFormat */
  uint32_t pixel_formats[8];
};

struct SM50_IA_INPUT_ELEMENT {
  uint32_t reg;
  uint32_t slot;
  uint32_t aligned_byte_offset;
  /** MTLAttributeFormat */
  uint32_t format;
  uint32_t step_function: 1;
  uint32_t step_rate: 31;
};

enum SM50_INDEX_BUFFER_FORMAT {
  SM50_INDEX_BUFFER_FORMAT_NONE = 0,
  SM50_INDEX_BUFFER_FORMAT_UINT16 = 1,
  SM50_INDEX_BUFFER_FORMAT_UINT32 = 2,
  SM50_INDEX_BUFFER_FORMAT_DYNAMIC = 3,
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  struct SM50_IA_INPUT_ELEMENT *elements;
};

struct SM50_SHADER_GS_PASS_THROUGH_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
};

struct SM50_SHADER_ROOT_SIGNATURE_DATA {
  void *next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  const void* bytecode;
  size_t bytecode_length;
};

AIRCONV_API int SM50Initialize(
  const void *pBytecode, size_t BytecodeSize, sm50_shader_t *ppShader,
  struct MTL_SHADER_REFLECTION *pRefl, sm50_error_t *ppError
);
AIRCONV_API void SM50Destroy(sm50_shader_t pShader);
AIRCONV_API int SM50Compile(
  sm50_shader_t pShader, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API void SM50GetCompiledBitcode(
  sm50_bitcode_t pBitcode, struct SM50_COMPILED_BITCODE *pData
);
AIRCONV_API void SM50DestroyBitcode(sm50_bitcode_t pBitcode);
AIRCONV_API size_t SM50GetErrorMessage(sm50_error_t pError, char *pBuffer, size_t BufferSize);
AIRCONV_API void SM50FreeError(sm50_error_t pError);

AIRCONV_API int SM50CompileTessellationPipelineHull(
  sm50_shader_t pVertexShader, sm50_shader_t pHullShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pHullShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API int SM50CompileTessellationPipelineDomain(
  sm50_shader_t pHullShader, sm50_shader_t pDomainShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pDomainShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);

AIRCONV_API int SM50CompileGeometryPipelineVertex(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pVertexShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);
AIRCONV_API int SM50CompileGeometryPipelineGeometry(
  sm50_shader_t pVertexShader, sm50_shader_t pGeometryShader,
  struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *pGeometryShaderArgs,
  const char *FunctionName, sm50_bitcode_t *ppBitcode, sm50_error_t *ppError
);

AIRCONV_API void SM50GetArgumentsInfo(
  sm50_shader_t pShader, struct MTL_SM50_SHADER_ARGUMENT *pConstantBuffers,
  struct MTL_SM50_SHADER_ARGUMENT *pArguments
);

#ifdef __cplusplus
};

inline std::string SM50GetErrorMessageString(sm50_error_t pError) {
  std::string str;
  str.resize(256);
  auto size = SM50GetErrorMessage(pError, str.data(), str.size());
  str.resize(size);
  return str;
};

#endif

#endif
