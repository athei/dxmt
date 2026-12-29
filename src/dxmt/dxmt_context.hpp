/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "Metal.hpp"
#include "dxmt_buffer.hpp"
#include "dxmt_command.hpp"
#include "dxmt_command_clear.hpp"
#include "dxmt_counter.hpp"
#include "dxmt_deptrack.hpp"
#include "dxmt_occlusion_query.hpp"
#include "dxmt_presenter.hpp"
#include "dxmt_residency.hpp"
#include "dxmt_sampler.hpp"
#include "dxmt_scaler.hpp"
#include "dxmt_statistics.hpp"
#include "dxmt_texture.hpp"
#include "log/log.hpp"
#include "rc/util_rc_ptr.hpp"
#include "airconv_public.h"
#include <cassert>

#define DXMT_IMPLEMENT_ME __builtin_unreachable();
#define DXMT_UNREACHABLE __builtin_unreachable();

namespace dxmt {

constexpr size_t kCommandChunkCPUHeapSize = 0x400000;
constexpr size_t kCommandChunkGPUHeapSize = 0x400000;
constexpr size_t kEncodingContextCPUHeapSize = 0x100000;
constexpr size_t kEncodingContextCPUHeapLifetime = 600;

constexpr auto kIntrapassControlBitIgnoreUAVWaW = 1ull << 1;

inline std::size_t
align_forward_adjustment(const void *const ptr, const std::size_t &alignment) noexcept {
  const auto iptr = reinterpret_cast<std::uintptr_t>(ptr);
  const auto aligned = (iptr - 1u + alignment) & -alignment;
  return aligned - iptr;
}

inline void *
ptr_add(const void *const p, const std::uintptr_t &amount) noexcept {
  return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(p) + amount);
}

enum class PipelineStage { Vertex = 0, Pixel = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5 };

enum class PipelineKind { Ordinary, Tessellation, Geometry };

constexpr unsigned kStages = 6;
constexpr unsigned kSRVBindings = 128;
constexpr unsigned kUAVBindings = 64;
constexpr unsigned kVertexBufferSlots = 32;
constexpr unsigned kStreamOutputSlots = 4;
/* The offset of SOSetTargets that continues at the filled size */
constexpr unsigned kStreamOutputAppend = 0xffffffff;
/* The arguments of DrawInstancedIndirect and DrawIndexedInstancedIndirect */
constexpr size_t kDrawArgumentsSize = 4 * sizeof(uint32_t);
constexpr size_t kDrawIndexedArgumentsSize = 5 * sizeof(uint32_t);

struct VertexBufferBinding {
  Rc<Buffer> buffer;
  unsigned offset;
  unsigned stride;
};

struct ConstantBufferBinding {
  Rc<Buffer> buffer;
  unsigned offset;
};

struct SamplerBinding {
  Rc<Sampler> sampler;
};

struct ResourceViewBinding {
  uint64_t viewId;
  Rc<Buffer> buffer;
  Rc<Texture> texture;
  BufferSlice slice;
};

struct UnorderedAccessViewBinding {
  uint64_t viewId;
  Rc<Buffer> buffer;
  Rc<Texture> texture;
  Rc<Counter> counter;
  BufferSlice slice;
};

struct StreamOutputBinding {
  Rc<Buffer> buffer;
};

/* What the vertex function of the emulated stream output reads for a draw;
   airconv's dxmt_stream_output_draw has the same layout */
struct SO_DRAW_RECORD {
  /* where each output slot takes the first vertex of the draw */
  uint64_t buffer_handle[kStreamOutputSlots];
  /* the first index of an indexed draw */
  uint64_t index_buffer;
  /* the output vertices of the draw, counted over its instances, that are
     written: those of the primitives that fit into every slot */
  uint32_t vertex_limit;
  /* output vertices of an instance */
  uint32_t vertex_count;
  /* StartVertexLocation, or BaseVertexLocation of an indexed draw */
  int32_t base_vertex;
  /* indices that can be read at index_buffer */
  uint32_t index_limit;
  /* 0 without indices, or 2 or 4 */
  uint32_t index_size;
  uint32_t reserved;
  /* the cuts of STRIP_CUTS_TASK of an indexed strip the scan took in
     blocks, or 0 */
  uint64_t strip_cuts;
};

/* The positions of an indexed strip draw whose cut indices one function of
   the strip cut scan takes in one thread; dxmt_command.metal has the same */
constexpr uint32_t kStripCutsBlock = 1024;

/* The blocks the scan takes: one GPU thread carries them over, and its time
   grows with their number. Past them, the geometry pipeline takes the cuts of
   a primitive's own block alone. The emulated stream output numbers the
   primitives past them plainly when the scan saw no cut, and leaves them out
   otherwise. */
constexpr uint32_t kStripCutsMaxBlocks = 2048;

/* What a draw of an indexed strip passes to the vertex functions of the strip
   cut scan (dxmt_command.metal), which have the same struct. The scratch
   buffer at cuts holds 4 words, the blocks the scan carried, the primitives
   without a cut index of the draw, 1 when the scan saw no cut in a draw with
   more blocks than it carried, and one unused; then 4 words for each
   block: its last cut plus 1, its primitives without a cut, the last cut
   before it plus 1 and the primitives without a cut before it. A last cut
   of 0 is none. */
struct STRIP_CUTS_TASK {
  /* the arguments of an indirect draw, or 0 for count and start */
  uint64_t arguments;
  /* index 0, at the offset of IASetIndexBuffer */
  uint64_t index_buffer;
  /* the scratch buffer, or 0 for a draw of one block, which so_draw_prologue
     scans alone */
  uint64_t cuts;
  /* indices that can be read at index_buffer */
  uint32_t index_limit;
  /* 2 or 4 */
  uint32_t index_size;
  uint32_t count;
  uint32_t start;
  /* the indices of a primitive of the strip: 2 for a line strip, 3 for a
     triangle strip, 4 for a line strip with adjacency */
  uint32_t window;
  /* the blocks the scratch buffer has room for */
  uint32_t blocks;
};

/* What a draw passes to the vertex function so_draw_prologue (dxmt_command.metal),
   which has the same struct: the draw's output cannot be counted here, so
   the function counts it, advances the filled sizes and writes the
   SO_DRAW_RECORD and the arguments of the draw */
struct SO_DRAW_TASK {
  struct {
    /* the 32-bit filled size of the target, and where the function writes
       the one after the draw: another place, so that a function that runs
       twice advances it once */
    uint64_t filled;
    uint64_t filled_out;
    uint64_t buffer;
    uint32_t size;
    /* 0 for a slot the declaration does not write */
    uint32_t stride;
  } slots[kStreamOutputSlots];
  /* the arguments of an indirect draw, or 0 for the ones below */
  uint64_t arguments;
  uint64_t record_out;
  uint64_t draw_arguments_out;
  /* a StreamOutputCounters, or 0 */
  uint64_t counters_out;
  uint64_t index_buffer;
  uint32_t index_buffer_size;
  uint32_t index_size;
  uint32_t count;
  uint32_t instance_count;
  uint32_t start;
  int32_t base_vertex;
  uint32_t start_instance;
  uint32_t topology_lead;
  uint32_t topology_step;
  uint32_t vertices_per_primitive;
  /* the declaration writes a slot that has no target */
  uint32_t unbound;
  /* StreamOutputDraw::rasterized */
  uint32_t rasterized;
  /* of an indexed strip, the scan of its cuts; window 0 for other draws */
  STRIP_CUTS_TASK cuts;
};

/* What a DrawAuto passes to the vertex function so_draw_auto, which writes
   the arguments of the draw from a filled size only the GPU knows, and the
   dispatch arguments of a draw through the geometry pipeline to dispatch_out
   unless it is 0 */
struct SO_DRAW_AUTO_TASK {
  uint64_t filled;
  uint64_t arguments_out;
  uint32_t offset;
  uint32_t stride;
  uint64_t dispatch_out;
  uint64_t max_object_threadgroups;
  uint32_t vertex_count_per_warp;
  uint32_t reserved;
};

/* Bytes of the encoder's argument buffer a stream output draw takes: its
   SO_DRAW_RECORD or SO_DRAW_TASK, then the SO_DRAW_AUTO_TASK of a DrawAuto */
constexpr size_t kStreamOutputDrawTaskOffset = 272;
constexpr size_t kStreamOutputDrawArgumentSize = 320;
static_assert(sizeof(SO_DRAW_TASK) <= kStreamOutputDrawTaskOffset);
static_assert(sizeof(SO_DRAW_RECORD) <= kStreamOutputDrawTaskOffset);
static_assert(kStreamOutputDrawTaskOffset + sizeof(SO_DRAW_AUTO_TASK) <= kStreamOutputDrawArgumentSize);

/* What the mesh function of a geometry shader that streams out reads; airconv's
   dxmt_geometry_stream_output has the same layout. The count pass takes its
   own from the encoding thread, the write pass one so_geometry_prologue writes. */
struct SO_GEOMETRY_RECORD {
  /* where each output slot takes the first vertex of the draw */
  uint64_t buffer_handle[kStreamOutputSlots];
  /* the primitives each mesh threadgroup emits, in the order of the draw */
  uint64_t counts;
  /* the position of each one's first primitive */
  uint64_t firsts;
  /* the primitives of each stream that are written, those that fit into
     every slot of the stream */
  uint32_t limit[kStreamOutputStreams];
};

/* What a draw through a geometry shader that streams out passes to the vertex
   function so_geometry_prologue (dxmt_command.metal), which has the same
   struct */
struct SO_GEOMETRY_TASK {
  /* as in SO_DRAW_TASK */
  struct {
    uint64_t filled;
    uint64_t filled_out;
    uint64_t buffer;
    uint32_t size;
    uint32_t stride;
  } slots[kStreamOutputSlots];
  uint64_t counts;
  uint64_t firsts;
  uint64_t record_out;
  /* a StreamOutputCounters, or 0 */
  uint64_t counters_out;
  /* the dispatch arguments of an indirect draw, or 0 for threadgroups */
  uint64_t dispatch;
  /* with dispatch: the draw arguments it was made from, and a flag the
     function sets when they had too many object threadgroups */
  uint64_t arguments;
  uint64_t omitted;
  /* the sums and the first positions in each stream of each block of
     kGeometryStreamOutputBlock mesh threadgroups */
  uint64_t blocks;
  /* the object threadgroups of the draw, and the mesh threadgroups of each */
  uint32_t threadgroups;
  uint32_t mesh_threadgroups;
  uint32_t vertices_per_primitive;
  /* the streams of the counts, and the stream of each slot */
  uint32_t streams;
  uint32_t slot_streams[kStreamOutputSlots];
  /* a bit for each stream that writes a slot without a target */
  uint32_t unbound;
  /* the blocks the counts can take; with 1, so_geometry_prologue adds them
     up alone */
  uint32_t block_count;
};

/* The mesh threadgroups whose counts so_geometry_block_sums and
   so_geometry_block_firsts add up in one thread each; dxmt_command.metal has
   the same */
constexpr uint32_t kGeometryStreamOutputBlock = 1024;

/* Bytes of the encoder's argument buffer such a draw takes: its
   SO_GEOMETRY_TASK, then the SO_GEOMETRY_RECORD of the count pass */
constexpr size_t kGeometryStreamOutputRecordOffset = 240;
constexpr size_t kGeometryStreamOutputArgumentSize = 304;
static_assert(sizeof(SO_GEOMETRY_TASK) <= kGeometryStreamOutputRecordOffset);
static_assert(kGeometryStreamOutputRecordOffset + sizeof(SO_GEOMETRY_RECORD) <= kGeometryStreamOutputArgumentSize);

/* The mesh threadgroups a direct draw through a geometry shader that streams
   out can have: 2048 blocks, so so_geometry_prologue adds up at most 2048
   block sums of each stream in one GPU thread. One thread adding up 16000
   counts took 8.3 ms; at 64000 it took 26 ms and Metal reported a GPU hang.
   Where Metal's limit lies is not known. */
constexpr uint64_t kGeometryStreamOutputMaxMeshThreadgroups = 2048 * uint64_t(kGeometryStreamOutputBlock);

/* The mesh threadgroups an indirect draw through a geometry shader that
   streams out can have: the counts of so many fit into its scratch buffer */
constexpr uint32_t kGeometryStreamOutputIndirectThreadgroups = 1 << 16;

/* A draw through a geometry shader that streams out */
struct GeometryStreamOutputDraw {
  /* stride of each slot the declaration writes, 0 for the others */
  uint32_t strides[kStreamOutputSlots];
  /* of the output topology of the geometry shader */
  uint32_t vertices_per_primitive;
  /* the mesh threadgroups of an object threadgroup: the input primitives of
     a warp times the geometry shader instances */
  uint32_t mesh_threadgroups;
  /* the streams the declaration writes, from 0 on, and the stream of each
     slot it writes */
  uint32_t streams;
  uint32_t slot_streams[kStreamOutputSlots];
};

/* A draw through the emulated stream output */
struct StreamOutputDraw {
  /* stride of each slot the declaration writes, 0 for the others */
  uint32_t strides[kStreamOutputSlots];
  /* The topology as numbers: the vertices it takes before its first
     primitive, the vertices each primitive adds, and the vertices of a
     primitive of the list that is written */
  uint8_t topology_lead;
  uint8_t topology_step;
  uint8_t vertices_per_primitive;
  /* 0 without indices, or 2 or 4 */
  uint8_t index_size;
  /* The list primitive the draw is encoded with */
  WMTPrimitiveType primitive_type;
  /* The pipeline rasterizes the draw, so it runs also when nothing is
     written */
  bool rasterized;
  /* The offset of IASetIndexBuffer */
  uint32_t index_buffer_offset;
  /* The arguments of the D3D11 draw. An indirect draw and DrawAuto leave
     them 0. */
  uint32_t count;
  uint32_t instance_count;
  uint32_t start;
  int32_t base_vertex;
  uint32_t start_instance;
};

enum class EncoderType {
  Null,
  Render,
  Compute,
  Blit,
  Clear,
  Resolve,
  Present,
  SpatialUpscale,
  SignalEvent,
  TemporalUpscale,
  WaitForEvent,
  SampleTimestamp,
};

struct EncoderData {
  EncoderType type;
  EncoderData *next = nullptr;
  EncoderId id;
  FenceSet fence_wait;
  FenceSet fence_update;
  EncoderBarrierState barrier_state;
};

struct GSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t vertex_count_per_warp;
};

struct TSDispatchArgumentsMarshal {
  WMT::Reference<WMT::Buffer> draw_arguments;
  uint64_t draw_arguments_va;
  uint64_t max_object_threadgroups;
  WMT::Buffer dispatch_arguments_buffer;
  uint64_t dispatch_arguments_va;
  uint32_t control_point_count;
  uint32_t patch_per_group;
};

struct RenderEncoderColorAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  struct WMTClearColor clear_color;
  TextureViewRef resolve_attachment;
  uint16_t resolve_level;
  uint16_t resolve_slice;
  uint32_t resolve_depth_plane;
};

struct RenderEncoderDepthAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  float clear_depth;
};

struct RenderEncoderStencilAttachmentData {
  TextureViewRef attachment;
  enum WMTLoadAction load_action;
  enum WMTStoreAction store_action;
  uint16_t level;
  uint16_t slice;
  uint32_t depth_plane;
  uint8_t clear_stencil;
};

/* What used the textures that resolves write to, before the resolves */
struct ResolveDestinations {
  /* Of the last resolve */
  EncoderId resolve = 0;
  /* The last to read or write one of them */
  EncoderId last_access = 0;
  /* The last write and the reads since, of those less than kLane before the resolve */
  FenceSet accesses;

  void
  merge(const ResolveDestinations &other) {
    resolve = std::max(resolve, other.resolve);
    last_access = std::max(last_access, other.last_access);
    accesses.merge(other.accesses);
  }
};

/* The scissors a render pass with several viewports can take. Metal's driver keeps them in a store of 65535 and calls
   abort() in the draw that fills it (FB26113657): as many for each set as the pass has viewports, and for each tile
   dispatch one, and all of them again for the draw after it. Viewports have such a store as well. One count of both is
   kept, which ends a pass before either can be full. */
constexpr uint32_t kPassRectangles = 65535;

struct RenderEncoderData : EncoderData {
  std::array<RenderEncoderColorAttachmentData, 8> colors;
  RenderEncoderDepthAttachmentData depth;
  RenderEncoderStencilAttachmentData stencil;
  uint8_t default_raster_sample_count;
  uint16_t render_target_array_length;
  uint32_t render_target_height;
  uint32_t render_target_width;
  std::vector<GSDispatchArgumentsMarshal> gs_arg_marshal_tasks;
  std::vector<TSDispatchArgumentsMarshal> ts_arg_marshal_tasks;
  wmtcmd_render_nop cmd_head;
  wmtcmd_base *cmd_tail;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  uint64_t encoder_id_vertex;
  FenceSet fence_wait_vertex;
  FenceSet fence_update_vertex;
  /* The waits of the fragment and the vertex stage as the accesses asked
     for them, before endPass() simplifies them */
  FenceSet fence_wait_strong;
  FenceSet fence_wait_vertex_strong;
  /* The passes whose fragments wrote what this one's pixel shaders load, or stored what they use in atomics, or read as a
     shader resource what they write through a UAV */
  FenceSet fragment_reads;
  void *allocated_argbuf_mapping;
  uint8_t dsv_planar_flags;
  uint8_t dsv_readonly_flags;
  uint8_t render_target_count;
  bool use_visibility_result = 0;
  bool use_tessellation = 0;
  bool use_geometry = 0;
  /* What the pass took of kPassRectangles, and its viewports */
  uint32_t rectangles = 0;
  uint32_t viewport_count = 1;
  /* The pass before had no room for more rectangles. Its last draw and this one's first can need a tile dispatch
     between them, so the two are not merged. */
  bool keep_apart = 0;
  /* The vertex stage of the first of the passes merged into this one */
  EncoderId first_id = 0;
  /* Of the resolves that the pass took */
  ResolveDestinations resolved;
  /* A resolve of an attachment follows that the pass could not take while it loaded one (canResolveInPass) */
  bool resolve_waits = 0;
  /* pre-raster memory barriers encoded so far */
  uint32_t pre_raster_barriers = 0;
  TileBarrierPSOKey tile_barrier_pso_key = {};
  WMT::RenderPipelineState last_pso = {};
};

struct ComputeEncoderData : EncoderData {
  wmtcmd_compute_nop cmd_head;
  wmtcmd_base *cmd_tail;
  WMT::Buffer allocated_argbuf;
  uint64_t allocated_argbuf_offset;
  void *allocated_argbuf_mapping;
};

struct BlitEncoderData : EncoderData {
  wmtcmd_blit_nop cmd_head;
  wmtcmd_base *cmd_tail;
};

struct ClearEncoderData : EncoderData {
  union {
    WMTClearColor color;
    std::pair<float, uint8_t> depth_stencil;
  };
  TextureViewRef attachment;
  unsigned clear_dsv;
  unsigned array_length;
  unsigned width;
  unsigned height;

  ClearEncoderData() {}
};

struct ResolveEncoderData : EncoderData {
  TextureViewRef src;
  TextureViewRef dst;
  ResolveDestinations destination;
};

class Presenter;

struct PresentData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  Rc<Presenter> presenter;
  double after;
  DXMTPresentMetadata metadata;
};

struct SpatialUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> backbuffer;
  WMT::Reference<WMT::Texture> upscaled;
  Rc<SpatialScaler> scaler;
};

struct SignalEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct WaitForEventData : EncoderData {
  WMT::Reference<WMT::Event> event;
  uint64_t value;
};

struct SampleTimestampData: EncoderData {
  uint64_t readback_index;
  // TODO: small_vector opt
  std::vector<Rc<TimestampQuery>> queries;
};

struct TemporalUpscaleData : EncoderData {
  WMT::Reference<WMT::Texture> input;
  WMT::Reference<WMT::Texture> output;
  WMT::Reference<WMT::Texture> depth;
  WMT::Reference<WMT::Texture> motion_vector;
  WMT::Reference<WMT::Texture> exposure;
  Rc<TemporalScaler> scaler;
  WMTFXTemporalScalerProps props;
};

template <PipelineKind kind>
constexpr DXMT_RESOURCE_RESIDENCY
GetResidencyMask(PipelineStage type, bool read, bool write) {
  switch (type) {
  case PipelineStage::Vertex:
    if constexpr (kind == PipelineKind::Tessellation)
      return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
    else if constexpr (kind == PipelineKind::Geometry)
      return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_GS_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_GS_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
    else
      return (read ? DXMT_RESOURCE_RESIDENCY_VERTEX_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
             (write ? DXMT_RESOURCE_RESIDENCY_VERTEX_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Pixel:
    return (read ? DXMT_RESOURCE_RESIDENCY_FRAGMENT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_FRAGMENT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Hull:
    return (read ? DXMT_RESOURCE_RESIDENCY_OBJECT_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_OBJECT_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Geometry:
    return (read ? DXMT_RESOURCE_RESIDENCY_MESH_GS_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_MESH_GS_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Domain:
    return (read ? DXMT_RESOURCE_RESIDENCY_MESH_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_MESH_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  case PipelineStage::Compute:
    return (read ? DXMT_RESOURCE_RESIDENCY_READ : DXMT_RESOURCE_RESIDENCY_NULL) |
           (write ? DXMT_RESOURCE_RESIDENCY_WRITE : DXMT_RESOURCE_RESIDENCY_NULL);
  }
  DXMT_UNREACHABLE;
}

enum DXMT_ENCODER_LIST_OP {
  DXMT_ENCODER_LIST_OP_SWAP = 0,
  DXMT_ENCODER_LIST_OP_SYNCHRONIZE = 1,
};

class CommandQueue;

struct AllocatedTempBufferSlice {
  WMT::Buffer gpu_buffer;
  uint64_t offset;
  uint64_t gpu_address;
};

class ArgumentEncodingContext {
  friend struct SimpleCommandContext<ArgumentEncodingContext>;
private:
  template <PipelineStage stage> void track(GenericAccessTracker &tracker, int flags);

public:
  template <PipelineStage stage>
  void
  trackBuffer(BufferAllocation *allocation, int flags) {
    retainAllocation(allocation);
    if (allocation->flags().test(BufferAllocationFlag::GpuReadonly))
      return;
    auto &tracker = allocation->fenceTrackers[allocation->currentSuballocation()];
    track<stage>(tracker, flags);
  }

public:
  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Buffer> const &buffer, unsigned offset, unsigned length, int flags) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    return {allocation, allocation->currentSuballocationOffset()};
  }

  template<PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferView const &, uint32_t>
  access(Rc<Buffer> const &buffer, uint64_t viewId, int flags) {
    auto allocation = buffer->current();
    trackBuffer<stage>(allocation, flags);
    auto &view = buffer->view_(viewId, allocation);
    return {view, allocation->currentSuballocationOffset(view.suballocation_texel)};
  }

  template<PipelineStage stage = PipelineStage::Compute>
  WMT::Texture
  access(Rc<Texture> const &texture, unsigned level, unsigned slice, int flags) {
    auto allocation = texture->current();
    retainAllocation(allocation);
    if (unlikely(allocation->aliasedBuffer.ptr() != nullptr)) {
      trackBuffer<stage>(allocation->aliasedBuffer.ptr(), flags);
    } else if (!allocation->flags().test(TextureAllocationFlag::GpuReadonly)) {
      if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly))) {
        track<stage>(allocation->fenceTrackers[0], flags);
      } else {
        auto &tracker = allocation->fenceTrackers[slice * allocation->descriptor->miplevelCount() + level];
        track<stage>(tracker, flags);
      }
    }
    return allocation->texture();
  }

  template<PipelineStage stage = PipelineStage::Compute>
  TextureView &
  access(Rc<Texture> const &texture, uint64_t viewId, int flags) {
    assert(viewId);
    auto allocation = texture->current();
    retainAllocation(allocation);
    auto &view = texture->view(viewId, allocation);
    if (unlikely(allocation->aliasedBuffer.ptr() != nullptr)) {
      trackBuffer<stage>(allocation->aliasedBuffer.ptr(), flags);
    } else if (!allocation->flags().test(TextureAllocationFlag::GpuReadonly)) {
      if (likely(allocation->flags().test(TextureAllocationFlag::ShaderReadonly))) {
        track<stage>(allocation->fenceTrackers[0], flags);
      } else {
        TextureViewKey view = viewId;
        for (unsigned slice = view.array_start; slice < view.array_end; slice++) {
          for (unsigned level = view.mip_start; level < view.mip_end; level++) {
            auto &tracker = allocation->fenceTrackers[slice * view.mip_count + level];
            track<stage>(tracker, flags);
          }
        }
      }
    }
    return view;
  }

  /* The last encoder that accessed one of the view's subresources, or 0 */
  EncoderId
  lastAccess(Rc<Texture> const &texture, TextureViewKey view) {
    auto allocation = texture->current();
    if (auto buffer = allocation->aliasedBuffer.ptr())
      return buffer->fenceTrackers[buffer->currentSuballocation()].lastAccess();
    if (allocation->flags().test(TextureAllocationFlag::ShaderReadonly))
      return allocation->fenceTrackers[0].lastAccess();
    EncoderId last = 0;
    for (unsigned slice = view.array_start; slice < view.array_end; slice++)
      for (unsigned level = view.mip_start; level < view.mip_end; level++)
        last = std::max(last, allocation->fenceTrackers[slice * view.mip_count + level].lastAccess());
    return last;
  }

  CounterAllocation *getCounterAllocation(Rc<Counter> const &counter);

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter, Rc<Buffer> const &buffer_to_synchronize) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    trackBuffer<stage>(buffer_to_synchronize->current(), ResourceAccess::All);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage = PipelineStage::Compute>
  std::pair<BufferAllocation *, uint64_t>
  access(Rc<Counter> const &counter) {
    auto allocation = getCounterAllocation(counter);
    retainAllocation(allocation);
    return {allocation->buffer(), allocation->offset()};
  }

  template <PipelineStage stage>
  void
  bindConstantBuffer(unsigned slot, unsigned offset, Rc<Buffer> &&buffer) {
    unsigned idx = slot + 14 * unsigned(stage);
    auto &entry = cbuf_[idx];
    entry.offset = offset;
    entry.buffer = std::move(buffer);
  }

  template <PipelineStage stage>
  void
  bindConstantBufferOffset(unsigned slot, unsigned offset) {
    unsigned idx = slot + 14 * unsigned(stage);
    auto &entry = cbuf_[idx];
    entry.offset = offset;
  }

  template <PipelineStage stage>
  void
  bindSampler(unsigned slot, Rc<Sampler> sampler) {
    unsigned idx = slot + 16 * unsigned(stage);
    auto &entry = sampler_[idx];
    entry.sampler = sampler;
  }

  template <PipelineStage stage>
  void
  bindBuffer(unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, BufferSlice slice) {
    unsigned idx = slot + kSRVBindings * unsigned(stage);
    auto &entry = resview_[idx];
    entry.texture = {};
    entry.buffer = std::move(buffer);
    entry.viewId = viewId;
    entry.slice = slice;
  }

  template <PipelineStage stage>
  void
  bindTexture(unsigned slot, Rc<Texture> &&texture, uint64_t viewId) {
    unsigned idx = slot + kSRVBindings * unsigned(stage);
    auto &entry = resview_[idx];
    entry.buffer = {};
    entry.texture = std::move(texture);
    entry.viewId = viewId;
  }

  template <PipelineStage stage>
  void bindOutputBuffer(unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice);

  template <PipelineStage stage> void bindOutputTexture(unsigned slot, Rc<Texture> &&texture, uint64_t viewId);

  /* An offset other than kStreamOutputAppend redefines the filled size of
     the buffer, as SOSetTargets does */
  void
  bindStreamOutputBuffer(unsigned slot, unsigned offset, Rc<Buffer> &&buffer) {
    auto &entry = so_[slot];
    entry.buffer = std::move(buffer);
    bindStreamOutputBufferOffset(slot, offset);
  }

  void
  bindStreamOutputBufferOffset(unsigned slot, unsigned offset) {
    auto &entry = so_[slot];
    if (!entry.buffer.ptr() || offset == kStreamOutputAppend)
      return;
    entry.buffer->streamOutput.filled = offset;
    entry.buffer->streamOutput.on_gpu = false;
  }

  void
  bindVertexBuffer(unsigned slot, unsigned offset, unsigned stride, Rc<Buffer> &&buffer) {
    auto &entry = vbuf_[slot];
    entry.buffer = std::move(buffer);
    entry.offset = offset;
    entry.stride = stride;
  }

  void
  bindVertexBufferOffset(unsigned slot, unsigned offset, unsigned stride) {
    auto &entry = vbuf_[slot];
    entry.offset = offset;
    entry.stride = stride;
  }

  void
  bindIndexBuffer(Rc<Buffer> &&buffer) {
    ibuf_ = std::move(buffer);
  }

  std::pair<WMT::Buffer, uint64_t>
  currentIndexBuffer() {
    // because of indirect draw, we can't predicate the accessed buffer range
    auto [ibuf_alloc, offset] = access<PipelineStage::Vertex>(ibuf_, 0, ibuf_->length(), ResourceAccess::Read);
    return {ibuf_alloc->buffer(), offset};
  };

  void clearState() {
    vbuf_ = {{}};
    ibuf_ = {};
    cbuf_ = {{}};
    sampler_ = {{}};
    resview_ = {{}};
    om_uav_ = {{}};
    cs_uav_ = {{}};
    so_ = {{}};
  }

  template <PipelineKind kind> void encodeVertexBuffers(uint32_t ia_slot_mask, uint64_t argument_buffer_offset);
  template <PipelineStage stage, PipelineKind kind>
  void encodeConstantBuffers(
      const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *constant_buffers,
      uint64_t argument_buffer_offset
  );
  template <PipelineStage stage, PipelineKind kind>
  void encodeShaderResources(
      const MTL_SHADER_REFLECTION *reflection, const MTL_SM50_SHADER_ARGUMENT *arguments,
      uint64_t argument_buffer_offset
  );
  /* Writes the handles that a shader with SM50_SHADER_FLAG_MINLOD_CLAMP reads behind its other arguments */
  template <PipelineStage stage>
  void
  encodeUnlimitedSamplers(const MTL_SHADER_REFLECTION *reflection, uint64_t argument_buffer_offset) {
    auto *handles = getMappedArgumentBuffer<uint64_t, stage == PipelineStage::Compute>(argument_buffer_offset) +
                    reflection->ArgumentTableQwords;
    for (uint32_t slots = reflection->SamplerSlotMask; slots; slots &= slots - 1) {
      auto &sampler = sampler_[16 * unsigned(stage) + std::countr_zero(slots)].sampler;
      auto [handle, cube_handle] = sampler ? sampler->unlimitedHandles(device_)
                                           : std::pair{dummy_sampler_info_.gpu_resource_id,
                                                       dummy_sampler_info_.gpu_resource_id};
      *handles++ = handle;
      *handles++ = cube_handle;
    }
  }
  /* Records that the draws after it write the bound stream output targets.
     Needed once per render encoder and after each change of the targets. */
  void trackStreamOutputTargets();

  /* The draws of the emulated stream output. argument_offset is where the
     draw has kStreamOutputDrawArgumentSize bytes of the encoder's argument
     buffer. The indirect draw takes the arguments of DrawInstancedIndirect,
     or of DrawIndexedInstancedIndirect when the draw has indices. */
  void drawStreamOutput(const StreamOutputDraw &draw, uint64_t argument_offset);
  void drawStreamOutputIndirect(
      const StreamOutputDraw &draw, uint64_t argument_offset, Rc<Buffer> const &arguments, uint32_t arguments_offset
  );
  void drawStreamOutputAuto(const StreamOutputDraw &draw, uint64_t argument_offset);

  /* A draw through a geometry shader that streams out encodes its mesh draw
     twice: after countGeometryStreamOutput, with the pipeline of the pass that
     counts, and after writeGeometryStreamOutput, with the pipeline set last.
     argument_offset is where the draw has kGeometryStreamOutputArgumentSize
     bytes of the encoder's argument buffer. A direct draw passes its object
     threadgroups, an indirect one its dispatch arguments and the GPU address
     of the draw arguments they are made from. False when the draw cannot
     stream out and is not to be encoded: a direct one with more than
     kGeometryStreamOutputMaxMeshThreadgroups, no pipeline of the count pass,
     or no scratch buffer. */
  bool countGeometryStreamOutput(
      const GeometryStreamOutputDraw &draw, uint64_t argument_offset, uint64_t threadgroups,
      AllocatedTempBufferSlice const *dispatch, uint64_t arguments
  );
  void writeGeometryStreamOutput(const GeometryStreamOutputDraw &draw, uint64_t argument_offset);

  /* Before a draw of an indexed triangle strip through the geometry
     pipeline: binds the cuts its object function reads at
     SM50_BINDING_INDEX_STRIP_CUTS. A draw of more than one block, and an
     indirect one, first runs the strip cut scan. argument_offset is where the
     draw has sizeof(STRIP_CUTS_TASK) bytes of the encoder's argument buffer.
     An indirect draw passes its arguments buffer and the GPU address of its
     arguments, a direct one null and its index count and start index. */
  void encodeGeometryStripCuts(
      uint64_t argument_offset, uint32_t index_buffer_offset, uint32_t index_size, uint32_t count, uint32_t start,
      Buffer *arguments, uint64_t arguments_address
  );

  /* The pipeline of the pass that counts, of the geometry pipeline set last */
  WMT::RenderPipelineState so_geometry_count_pso = {};

  /* DrawAuto without stream output: the vertices from the offset of vertex
     buffer 0 to its filled size. False when only the GPU knows the count;
     drawAutoArguments() then makes the arguments of an indirect draw. */
  bool drawAutoVertexCount(uint32_t &vertex_count);
  /* argument_offset is where the draw has sizeof(SO_DRAW_AUTO_TASK) bytes of
     the encoder's argument buffer. A draw through the geometry pipeline also
     passes where its dispatch arguments go, as the arguments of
     encodeGSDispatchArgumentsMarshal. */
  AllocatedTempBufferSlice drawAutoArguments(
      uint64_t argument_offset, AllocatedTempBufferSlice const *dispatch = nullptr,
      uint32_t vertex_count_per_warp = 0, uint64_t max_object_threadgroups = 0
  );

  void beginStreamOutputQuery(Rc<StreamOutputQuery> &&query);
  void endStreamOutputQuery(Rc<StreamOutputQuery> &&query);

  void retainAllocation(Allocation* allocation);

  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(WMT::Resource resource, DXMT_RESOURCE_RESIDENCY requested) {
    if constexpr (stage == PipelineStage::Compute) {
      auto &cmd = encodeComputeCommand<wmtcmd_compute_useresource>();
      cmd.type = WMTComputeCommandUseResource;
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
    } else {
      auto &cmd = encodeRenderCommand<wmtcmd_render_useresource>();
      cmd.type = WMTRenderCommandUseResource;
      cmd.resource = resource;
      cmd.usage = GetUsageFromResidencyMask(requested);
      cmd.stages = GetStagesFromResidencyMask(requested);
    }
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Counter *counter) {
    auto allocation = getCounterAllocation(counter)->buffer();
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, true, true);
    if (CheckResourceResidency(allocation->residencyState, encoder_id, requested)) {
      makeResident<stage, kind>(allocation->buffer(), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, bool read = true, bool write = false) {
    auto allocation = buffer->current();
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(allocation->residencyState, encoder_id, requested)) {
      makeResident<stage, kind>(allocation->buffer(), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Buffer *buffer, uint64_t viewId, bool read = true, bool write = false) {
    auto allocation = buffer->current();
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    if (CheckResourceResidency(buffer->residency(viewId, allocation), encoder_id, requested)) {
      makeResident<stage, kind>(buffer->view(viewId, allocation), requested);
    };
  }
  template <PipelineStage stage, PipelineKind kind>
  void
  makeResident(Texture *texture, uint64_t viewId, bool read = true, bool write = false) {
    auto allocation = texture->current();
    uint64_t encoder_id = currentEncoder()->id;
    DXMT_RESOURCE_RESIDENCY requested = GetResidencyMask<kind>(stage, read, write);
    auto &view = texture->view(viewId, allocation);
    if (CheckResourceResidency(view.residency, encoder_id, requested)) {
      makeResident<stage, kind>(view.texture, requested);
    };
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeRenderCommand() {
    assert(encoder_current->type == EncoderType::Render);
    auto encoder = static_cast<RenderEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    return *storage;
  }

  void
  encodeGSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t vertex_count_per_warp,
      WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id, uint32_t write_offset, uint64_t max_object_threadgroups
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->gs_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, vertex_count_per_warp}
    );
  }

  void
  encodeTSDispatchArgumentsMarshal(
      WMT::Buffer draw_args, uint64_t draw_args_resource_id, uint32_t draw_args_offset, uint32_t control_point_count,
      uint32_t patch_per_group, WMT::Buffer dispatch_args, uint64_t dispatch_args_resource_id, uint32_t write_offset,
      uint64_t max_object_threadgroups
  ) {
    assert(encoder_current->type == EncoderType::Render);
    auto data = static_cast<RenderEncoderData *>(encoder_current);
    data->ts_arg_marshal_tasks.push_back(
        {draw_args, draw_args_resource_id + draw_args_offset, max_object_threadgroups, dispatch_args,
         dispatch_args_resource_id + write_offset, control_point_count, patch_per_group}
    );
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeComputeCommand() {
    assert(encoder_current->type == EncoderType::Compute);
    auto encoder = static_cast<ComputeEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  encodeBlitCommand() {
    assert(encoder_current->type == EncoderType::Blit);
    auto encoder = static_cast<BlitEncoderData *>(encoder_current);
    auto storage = (cmd_struct *)allocate_cpu_heap(sizeof(cmd_struct), 16);
    encoder->cmd_tail->next.set(storage);
    encoder->cmd_tail = (wmtcmd_base *)storage;
    storage->next.set(nullptr);
    return *storage;
  }

  template <typename T>
  T *
  allocate() {
    return (new (allocate_cpu_heap(sizeof(T), alignof(T))) T());
  };

  void present(Rc<Texture> &texture, Rc<Presenter> &presenter, double after, DXMTPresentMetadata metadata);

  void upscale(Rc<Texture> &texture, Rc<Texture> &upscaled, Rc<SpatialScaler> &scaler);

  void upscaleTemporal(
      Rc<Texture> &input, Rc<Texture> &output, Rc<Texture> &depth, Rc<Texture> &motion_vector, TextureViewKey mvViewId,
      Rc<Texture> &exposure, Rc<TemporalScaler> &scaler, const WMTFXTemporalScalerProps &props
  );

  void signalEvent(uint64_t value);
  void signalEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);
  void waitEvent(WMT::Reference<WMT::Event> &&event, uint64_t value);

  uint64_t
  nextEncoderId() {
    return encoder_id_++;
  };

  void clearColor(Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, WMTClearColor color);
  void clearDepthStencil(
      Rc<Texture> &&texture, uint64_t viewId, unsigned arrayLength, unsigned flag, float depth, uint8_t stencil
  );
  void resolveTexture(Rc<Texture> &&src, TextureViewKey src_view, Rc<Texture> &&dst, TextureViewKey dst_view);

  RenderEncoderData *startRenderPass(
      uint8_t dsv_planar_flags, uint8_t dsv_readonly_flags, uint8_t render_target_count, uint64_t argument_buffer_size
  );
  EncoderData *startComputePass(uint64_t argument_buffer_size);
  EncoderData *startBlitPass();

  void endPass();

  constexpr EncoderData *
  currentEncoder() {
    assert(encoder_current);
    return encoder_current;
  }

  constexpr uint64_t
  currentEncoderId() {
    assert(encoder_current);
    return encoder_current->id;
  }

  constexpr RenderEncoderData *
  currentRenderEncoder() {
    assert(encoder_current && encoder_current->type == EncoderType::Render);
    return static_cast<RenderEncoderData *>(encoder_current);
  }

  void *
  allocate_cpu_heap(size_t size, size_t alignment) {
    assert(size < kEncodingContextCPUHeapSize);
    for (;;) {
      std::size_t adjustment = align_forward_adjustment((void *)cpu_buffer_offset_, alignment);
      auto aligned = cpu_buffer_offset_ + adjustment;
      cpu_buffer_offset_ = aligned + size;
      if (unlikely(cpu_buffer_offset_ >= kEncodingContextCPUHeapSize)) {
        current_buffer_chunk_++;
        while (current_buffer_chunk_ >= cpu_buffer_chunks_.size()) {
          cpu_buffer_chunks_.emplace_back();
        }
        auto &chunk = cpu_buffer_chunks_[current_buffer_chunk_];
        chunk.underused_times = 0;
        cpu_buffer_ = chunk.ptr;
        cpu_buffer_offset_ = 0;
        continue;
      }
      return ptr_add(cpu_buffer_, aligned);
    }
  }

  template <typename T, bool ComputeCommandEncoder = false>
  T *
  getMappedArgumentBuffer(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return reinterpret_cast<T *>(
          (char *)static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
      );
    return reinterpret_cast<T *>(
        (char *)static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_mapping + offset
    );
  }

  template <bool ComputeCommandEncoder = false>
  uint64_t
  getFinalArgumentBufferOffset(size_t offset) {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf_offset + offset;
  }

  template <bool ComputeCommandEncoder = false>
  WMT::Buffer
  getFinalArgumentBuffer() {
    if constexpr (ComputeCommandEncoder)
      return static_cast<ComputeEncoderData *>(encoder_current)->allocated_argbuf;
    return static_cast<RenderEncoderData *>(encoder_current)->allocated_argbuf;
  }

  std::pair<WMT::Buffer , size_t> allocateTempBuffer(size_t size, size_t alignment);
  
  AllocatedTempBufferSlice allocateTempBuffer1(size_t size, size_t alignment);

  /* Metal fails a command buffer with too many encoders for want of memory. Full ones are committed and go into parts,
     in order, and cmdbuf is the last one then, which is left to the caller */
  QueryReadbacks flushCommands(
      WMT::Reference<WMT::CommandBuffer> &cmdbuf, std::vector<WMT::Reference<WMT::CommandBuffer>> &parts,
      uint64_t seqId, uint64_t event_seq_id
  );

  uint64_t currentSeqId() {return seq_id_;}

  uint64_t currentFrameId() {return frame_id_;}

  CommandQueue& queue() { return queue_;}

  void
  $$setEncodingContext(uint64_t seq_id, uint64_t frame_id);

  void bumpVisibilityResultOffset();
  void beginVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  void endVisibilityResultQuery(Rc<VisibilityResultQuery> &&query);
  bool
  hasOpenVisibilityQuery() const {
    return active_visibility_query_count_ != 0;
  }
  void
  pushDeferredVisibilityQueries(Rc<VisibilityResultQuery> *list) {
    deferred_visibility_query_stack_.push_back(list);
  }
  void
  popDeferredVisibilityQueries() {
    assert(!deferred_visibility_query_stack_.empty());
    deferred_visibility_query_stack_.pop_back();
  }
  Rc<VisibilityResultQuery>
  currentDeferredVisibilityQuery(uint32_t query_id) {
    assert(!deferred_visibility_query_stack_.empty());
    return deferred_visibility_query_stack_.back()[query_id];
  }
  /* The queries of a command list executed by another one start at `first`
     in the list of the outer one */
  Rc<VisibilityResultQuery> *
  currentDeferredVisibilityQueries(uint32_t first) {
    assert(!deferred_visibility_query_stack_.empty());
    return deferred_visibility_query_stack_.back() + first;
  }

  void sampleTimestamp(Rc<TimestampQuery> &&query);

  void barrierOnQueue(WMT::CommandBuffer cmdbuf) {
    barrier_index_++;
    cmdbuf.encodeSignalEvent(barrier_event_, barrier_index_);
    cmdbuf.encodeWaitForEvent(barrier_event_, barrier_index_);
  };

  void resolveComputePassBarrier();

  void resolveRenderPassBarrier();

  FrameStatistics&
  currentFrameStatistics();

  void
  setCompatibilityFlag(FeatureCompatibility flag) {
    currentFrameStatistics().compatibility_flags.set(flag);
  }

  void
  setIntrapassBarrierControl(uint64_t control_bits) {
    intrapass_barrier_control_bits_ = control_bits;
  }

  ArgumentEncodingContext(CommandQueue &queue, WMT::Device device, InternalCommandLibrary &lib);
  ~ArgumentEncodingContext();

  uint32_t tess_num_output_control_point_element;
  uint32_t tess_threads_per_patch;

private:
  // Declared ahead of the command helpers below, which can build their pipelines through this
  // context in their constructors (SimpleCommandContext::getComputePipeline reads device_): members
  // start in declaration order, so declared after them it was still uninitialised memory there, and
  // a game could die at start in newComputePipelineStateWithDescriptor on a garbage device.
  WMT::Device device_;

public:
  InternalCommandLibrary &lib;
  EmulatedCommandContext emulated_cmd;
  ClearRTV<ArgumentEncodingContext> clear_rt_cmd;
  DepthStencilBlitContext blit_depth_stencil_cmd;
  MTLFXMVScaleContext mv_scale_cmd;
  TileBarrierContext tile_barrier_cmd;

private:
  DXMT_ENCODER_LIST_OP checkEncoderRelation(EncoderData* former, EncoderData* latter);
  bool hasDataDependency(EncoderData* from, EncoderData* to);
  bool isEncoderSignatureMatched(RenderEncoderData* former, RenderEncoderData* latter);
  RenderEncoderColorAttachmentData *isClearColorSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderDepthAttachmentData *isClearDepthSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);
  RenderEncoderStencilAttachmentData *isClearStencilSignatureMatched(ClearEncoderData* former, RenderEncoderData* latter);

  class ResolveSignatureMatchResult {
  public:
    RenderEncoderColorAttachmentData *src{};
    TextureViewRef dst{};
  };
  ResolveSignatureMatchResult isResolveSignatureMatched(RenderEncoderData *former, ResolveEncoderData *latter);
  bool canResolveInPass(RenderEncoderData *render, ResolveEncoderData *resolve);
  bool usesDestination(RenderEncoderData *render, const ResolveDestinations &destinations);

  std::array<VertexBufferBinding, kVertexBufferSlots> vbuf_;
  Rc<Buffer> ibuf_;

  std::array<ConstantBufferBinding, 14 * kStages> cbuf_;
  std::array<SamplerBinding, 16 * kStages> sampler_;
  std::array<ResourceViewBinding, kSRVBindings * kStages> resview_;

  std::array<UnorderedAccessViewBinding, kUAVBindings> om_uav_;
  std::array<UnorderedAccessViewBinding, kUAVBindings> cs_uav_;

  std::array<StreamOutputBinding, kStreamOutputSlots> so_;

  /* gpu_arguments is the address of the draw's arguments when only the GPU
     has them, or 0 */
  void encodeStreamOutputDraw(const StreamOutputDraw &draw, uint64_t argument_offset, uint64_t gpu_arguments);
  /* The address of the filled size of a buffer whose filled size is on the GPU */
  uint64_t streamOutputFilledAddress(Buffer *buffer);
  /* Encodes the draw of one point, or of points vertices, that runs a
     function of dxmt_command.metal with the task at argument_offset, and the
     barrier that lets the commands after it read what the function wrote */
  void encodeStreamOutputFunction(WMT::RenderPipelineState pso, uint64_t argument_offset, uint32_t points = 1);
  void encodePreRasterBarrier();
  /* Allocates the scratch buffer of task, whose other fields are set, and
     encodes strip_cuts_blocks with the task at argument_offset. Leaves cuts
     and blocks 0 when there is no scratch buffer. */
  void scanStripCuts(STRIP_CUTS_TASK &task, uint64_t argument_offset, AllocatedTempBufferSlice &scratch);

  /* The counters of the draws whose output the encoding thread knows */
  StreamOutputCounterSet so_counted_{};
  std::vector<Rc<StreamOutputQuery>> so_pending_queries_;
  unsigned so_active_queries_ = 0;
  /* The draws of the command buffer whose counters the GPU writes, and the
     buffers it writes them to */
  uint32_t so_gpu_draws_ = 0;
  std::vector<std::unique_ptr<StreamOutputReadbackBlock>> so_readback_blocks_;
  /* The scratch buffer of the geometry draw between its passes: the
     SO_GEOMETRY_RECORD of the write pass, the counts, the firsts and the
     blocks, of which there are so_geometry_blocks_ */
  AllocatedTempBufferSlice so_geometry_scratch_ = {};
  uint32_t so_geometry_blocks_ = 0;
  /* The flag so_geometry_prologue sets when it omits an indirect draw */
  std::unique_ptr<StreamOutputReadbackBlock> so_geometry_omitted_;
  /* The readback slot of the counters of a draw the GPU counts, or 0 */
  uint64_t streamOutputCountersAddress();

  WMT::Reference<WMT::SamplerState> dummy_sampler_;
  WMTSamplerInfo dummy_sampler_info_;
  WMT::Reference<WMT::Buffer> dummy_cbuffer_;
  void *dummy_cbuffer_host_;
  WMTBufferInfo dummy_cbuffer_info_;

  EncoderData encoder_head = {EncoderType::Null, nullptr, ~0ull};
  EncoderData *encoder_last = &encoder_head;
  EncoderData *encoder_current = nullptr;
  unsigned encoder_count_ = 0;
  
  uint64_t encoder_id_ = kParityLane; // actually important to not start from 0
  std::array<WMT::Reference<WMT::Fence>, kParityLane> fence_pool_;
  FenceLocalityCheck fence_locality_;

  uint64_t seq_id_;
  uint64_t frame_id_;

  struct chunk {
    void *ptr;
    size_t underused_times;

    chunk() {
      ptr = malloc(kEncodingContextCPUHeapSize);
      underused_times = 0;
    }
    chunk(const chunk &copy) = delete;
    chunk(chunk &&move) {
      ptr = move.ptr;
      underused_times = move.underused_times;
      move.ptr = nullptr;
    };
    ~chunk() {
      free(ptr);
      ptr = nullptr;
    }
  };
  std::vector<chunk> cpu_buffer_chunks_;
  uint32_t current_buffer_chunk_ = 0;
  void *cpu_buffer_;
  uint64_t cpu_buffer_offset_;

  VisibilityResultOffsetBumpState vro_state_;
  std::vector<Rc<VisibilityResultQuery>> pending_queries_;
  unsigned active_visibility_query_count_ = 0;
  Flags<FeatureCompatibility> compatibility_flag_;
  TimestampQueryState timestamp_state_;
  std::vector<Rc<VisibilityResultQuery> *> deferred_visibility_query_stack_;

  WMT::Reference<WMT::Event> barrier_event_;
  uint64_t barrier_index_ = 0;

  uint64_t intrapass_barrier_control_bits_ = 0;

  CommandQueue& queue_;
};

template <>
inline void
ArgumentEncodingContext::bindOutputBuffer<PipelineStage::Compute>(
    unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice
) {
  auto &entry = cs_uav_[slot];
  entry.texture = {};
  entry.buffer = std::move(buffer);
  entry.viewId = viewId;
  entry.counter = std::move(counter);
  entry.slice = slice;
}
template <>
inline void
ArgumentEncodingContext::bindOutputBuffer<PipelineStage::Pixel>(
    unsigned slot, Rc<Buffer> &&buffer, uint64_t viewId, Rc<Counter> &&counter, BufferSlice slice
) {
  auto &entry = om_uav_[slot];
  entry.texture = {};
  entry.buffer = std::move(buffer);
  entry.viewId = viewId;
  entry.counter = std::move(counter);
  entry.slice = slice;
}

template <>
inline void
ArgumentEncodingContext::bindOutputTexture<PipelineStage::Compute>(
    unsigned slot, Rc<Texture> &&texture, uint64_t viewId
) {
  auto &entry = cs_uav_[slot];
  entry.buffer = {};
  entry.texture = std::move(texture);
  entry.viewId = viewId;
}
template <>
inline void
ArgumentEncodingContext::bindOutputTexture<PipelineStage::Pixel>(
    unsigned slot, Rc<Texture> &&texture, uint64_t viewId
) {
  auto &entry = om_uav_[slot];
  entry.buffer = {};
  entry.texture = std::move(texture);
  entry.viewId = viewId;
}

template <PipelineStage stage>
inline void
ArgumentEncodingContext::track(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  auto id = current_encoder->encoder_id_vertex;
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusivePreRaster(
        id, current_encoder->fence_wait_vertex, barrier_state, flags & ResourceAccess::UAV
    );
  else
    tracker.accessSharedPreRaster(id, current_encoder->fence_wait_vertex, barrier_state);
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Compute>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentEncoder();
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusive(
        currentEncoderId(), current_encoder->fence_wait, barrier_state, flags & ResourceAccess::UAV
    );
  else
    tracker.accessShared(currentEncoderId(), current_encoder->fence_wait, barrier_state);
}

template <>
inline void
ArgumentEncodingContext::track<PipelineStage::Pixel>(GenericAccessTracker &tracker, int flags) {
  auto current_encoder = currentRenderEncoder();
  auto writer = flags & ResourceAccess::Load     ? tracker.lastExclusiveBefore(current_encoder->encoder_id_vertex)
                : flags & ResourceAccess::Atomic ? tracker.lastFragmentStoreBefore(current_encoder->encoder_id_vertex)
                                                 : 0;
  if (writer && currentEncoderId() - writer < kParityLane)
    current_encoder->fragment_reads.set(writer);
  if (!(flags & ResourceAccess::UAV) && flags & ResourceAccess::Load)
    tracker.sampledFragment(currentEncoderId());
  if (flags & (ResourceAccess::Store | ResourceAccess::Atomic))
    tracker.forEachSampledBefore(current_encoder->encoder_id_vertex, currentEncoderId(), [&](EncoderId reader) {
      current_encoder->fragment_reads.set(reader);
    });
  // a write that is not through a UAV is an attachment's
  if (flags & ResourceAccess::Store || (flags & (ResourceAccess::Write | ResourceAccess::UAV)) == ResourceAccess::Write)
    tracker.storedFragment(currentEncoderId());
  EncoderBarrierState &barrier_state = current_encoder->barrier_state;
  if (flags & ResourceAccess::Write)
    tracker.accessExclusiveFragment(
        currentEncoderId(), current_encoder->fence_wait, barrier_state, flags & ResourceAccess::UAV
    );
  else
    tracker.accessSharedFragment(currentEncoderId(), current_encoder->fence_wait, barrier_state);
  return;
}

} // namespace dxmt