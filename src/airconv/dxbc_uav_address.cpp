/*
 * Which elements a pixel shader accesses through its UAVs, as far as that tells whether two draws can meet at one.
 *
 * Direct3D orders the UAV accesses of draws. Metal does so within a tile only, so a draw has to start a new render pass if
 * its pixel shader can meet that of an earlier draw at an element that one of them writes. It cannot, or the order does not
 * matter, if all accesses of both draws to the UAV are of one of these classes (MTL_SM50_UAV_ADDRESS):
 *
 * - Operation: the same atomic of those that commute with themselves, without its result.
 * - CounterSlot: at slots that the invocation got from the view's counter.
 * - OwnPixel: at the texel at SV_Position.xy, or in a buffer at an element that is a sum of the column and of the row times
 *   a stride, which is a number or in a constant buffer.
 *
 * A rasterizer ordered view has no class of its own: Metal's raster order is between fragments of one pixel only.
 *
 * This follows the values of the temps through the shader's blocks. What it does not know stays unknown, and an access at
 * such an address has no class. The caller compares the views, the strides, the constants and the counters of the draws.
 */
#include "dxbc_converter.hpp"
#include "dxbc_instructions.hpp"
#include <algorithm>
#include <bit>
#include <optional>

using namespace dxmt::shader::common;

namespace dxmt::dxbc {

namespace {

/**
 * What is known of a register's component. A Number is x * X + y * Y + scale * C + add for the pixel's column X and row
 * Y, with y * C instead of y if it has a y and a constant. C is the component of a constant buffer that constant names
 * as MTL_SM50_UAV_ADDRESS::RowConstant does. All of it is modulo 2^32.
 */
struct Value {
  enum Kind {
    Number,
    /* The component add of SV_Position */
    Position,
    /* What an increment of the counter of the UAV range add returned */
    Slot
  } kind = Number;
  uint32_t x = 0, y = 0, scale = 0, add = 0, constant = 0;

  bool operator==(const Value &) const = default;

  bool
  literal() const {
    return kind == Number && !x && !y && !scale;
  }
};

using Known = std::optional<Value>;
using Vector = std::array<Known, 4>;
/* The temps' components that are known, by 4 * register + component */
using State = std::map<uint32_t, Value>;

Known
sum(const Known &a, const Known &b) {
  if (!a || !b || a->kind != Value::Number || b->kind != Value::Number)
    return {};
  if (a->constant && b->constant ? a->constant != b->constant
                                 : (a->constant && b->y) || (b->constant && a->y))
    return {};
  return Value{Value::Number,       a->x + b->x,     a->y + b->y, a->scale + b->scale,
               a->add + b->add, a->constant | b->constant};
}

Known
product(const Known &a, const Known &b) {
  if (!a || !b || a->kind != Value::Number || b->kind != Value::Number)
    return {};
  if (a->literal())
    return Value{Value::Number, b->x * a->add, b->y * a->add, b->scale * a->add, b->add * a->add, b->constant};
  if (b->literal())
    return product(b, a);
  auto is_row = [](const Value &v) { return v.y && !v.x && !v.scale && !v.add && !v.constant; };
  auto is_constant = [](const Value &v) { return v.scale && !v.x && !v.y && !v.add; };
  if (is_row(*b) && is_constant(*a))
    return product(b, a);
  if (is_row(*a) && is_constant(*b))
    return Value{.y = a->y * b->scale, .constant = b->constant};
  return {};
}

Known
shifted(const Known &a, const Known &by) {
  return by && by->literal() ? product(a, Value{.add = 1u << (by->add & 31)}) : Known{};
}

/* bfi: base below the bit offset, insert from there on. With all the bits up to the 32nd it is the sum as long as base has
   none above, and it has none if the step of a row is not smaller than the row, which each user of the address checks. */
Known
inserted(const Known &width, const Known &offset, const Known &insert, const Known &base) {
  if (!width || !offset || !width->literal() || !offset->literal() || width->add + offset->add != 32 || !insert || !base ||
      insert->x || insert->y != 1 || insert->scale || insert->add || insert->constant || base->y || base->scale || base->add >= base->x)
    return {};
  return sum(shifted(insert, offset), base);
}

class Reader {
public:
  Reader(ShaderInfo &info, uint32_t position) : info(info), position(position) {}

  std::map<uint32_t, MTL_SM50_UAV_ADDRESS> addresses;

  /* Runs the block's instructions on the state, and adds what they access to addresses if that is wanted. */
  void
  run(const BasicBlock &bb, State &state, bool add) {
    bb.instructions.for_each([&](const auto &inst) {
      if (add)
        access(state, inst);
      const Vector result = evaluate(state, inst);
      auto forget = patterns{
          [&](const DstOperand &dst) { write(state, dst, {}); },
          [&](const std::optional<DstOperand> &dst) {
            if (dst)
              write(state, *dst, {});
          },
          [](const auto &) {},
      };
      if constexpr (requires { inst.dst; })
        forget(inst.dst);
      if constexpr (requires { inst.dst0; }) {
        forget(inst.dst0);
        forget(inst.dst1);
      }
      if constexpr (requires { inst.dst_sin; }) {
        forget(inst.dst_sin);
        forget(inst.dst_cos);
      }
      if constexpr (requires { inst.dst_original; })
        forget(inst.dst_original);
      if constexpr (requires { inst.feedback; })
        forget(inst.feedback);
      if constexpr (requires { inst.dst_low; }) {
        forget(inst.dst_hi);
        write(state, inst.dst_low, result);
      } else if constexpr (requires { write(state, inst.dst, result); }) {
        write(state, inst.dst, result);
      }
    });
  }

private:
  static void
  write(State &state, const DstOperand &dst, const Vector &values) {
    auto temp = std::get_if<DstOperandTemp>(&dst);
    for (uint32_t i = 0; temp && i < 4; i++) {
      if (!(temp->_.mask >> i & 1))
        continue;
      if (values[i])
        state.insert_or_assign(temp->regid * 4 + i, *values[i]);
      else
        state.erase(temp->regid * 4 + i);
    }
  }

  Vector
  read(const State &state, const SrcOperand &src) const {
    Vector values;
    for (uint32_t i = 0; i < 4; i++)
      values[i] = std::visit(
          [&](const auto &from) -> Known {
            auto swizzle = from._.swizzle;
            const uint32_t component = swizzle[i];
            return from._.abs || from._.neg ? Known{} : read(state, from, component);
          },
          src
      );
    return values;
  }

  Known
  read(const State &state, const auto &from, uint32_t component) const {
    using From = std::remove_cvref_t<decltype(from)>;
    if constexpr (std::is_same_v<From, SrcOperandImmediate32>) {
      return Value{.add = from.uvalue[component]};
    } else if constexpr (std::is_same_v<From, SrcOperandTemp>) {
      auto found = state.find(from.regid * 4 + component);
      return found == state.end() ? Known{} : found->second;
    } else if constexpr (std::is_same_v<From, SrcOperandInput>) {
      return from.regid == position && component < 2 ? Known{{.kind = Value::Position, .add = component}} : Known{};
    } else if constexpr (std::is_same_v<From, SrcOperandConstantBuffer>) {
      auto slot = std::get_if<uint32_t>(&from.rangeindex), reg = std::get_if<uint32_t>(&from.regindex);
      return slot && reg ? Known{{.scale = 1, .constant = 1 + (*slot << 16 | *reg << 2 | component)}} : Known{};
    }
    return {};
  }

  /* What the instruction writes to dst, or to dst_low */
  Vector
  evaluate(const State &state, const auto &inst) const {
    auto each = [&](auto &&op, const auto &...src) {
      const Vector operands[] = {read(state, src)...};
      Vector values;
      for (uint32_t i = 0; i < 4; i++)
        values[i] = [&]<size_t... At>(std::index_sequence<At...>) {
          return op(operands[At][i]...);
        }(std::make_index_sequence<sizeof...(src)>());
      return values;
    };
    auto evaluated = patterns{
        [&](const InstMov &mov) {
          return mov._.saturate ? Vector{} : each([](const Known &a) { return a; }, mov.src);
        },
        [&](const InstConvert &convert) {
          if (convert.op != ConversionOp::FloatToUnsigned && convert.op != ConversionOp::FloatToSigned)
            return Vector{};
          return each(
              [](const Known &a) {
                return a && a->kind == Value::Position ? Known{{.x = !a->add, .y = a->add}} : Known{};
              },
              convert.src
          );
        },
        [&](const InstIntegerBinaryOp &binary) {
          return binary.op == IntegerBinaryOp::Add    ? each(sum, binary.src0, binary.src1)
                 : binary.op == IntegerBinaryOp::IShl ? each(shifted, binary.src0, binary.src1)
                                                      : Vector{};
        },
        [&](const InstIntegerBinaryOpWithTwoDst &binary) {
          return binary.op == IntegerBinaryOpWithTwoDst::IMul || binary.op == IntegerBinaryOpWithTwoDst::UMul
                     ? each(product, binary.src0, binary.src1)
                     : Vector{};
        },
        [&](const InstIntegerMAD &mad) {
          return each(
              [](const Known &a, const Known &b, const Known &c) { return sum(product(a, b), c); }, mad.src0, mad.src1,
              mad.src2
          );
        },
        [&](const InstBitFiledInsert &bfi) { return each(inserted, bfi.src0, bfi.src1, bfi.src2, bfi.src3); },
        [&](const InstAtomicImmIncrement &increment) {
          Vector values;
          values.fill(Value{.kind = Value::Slot, .add = increment.uav.range_id});
          return values;
        },
        [](const auto &) { return Vector{}; },
    };
    return evaluated(inst);
  }

  /* An access of size elements, or bytes of a raw buffer, at the address. operation is as in MTL_SM50_UAV_ADDRESS. */
  void
  add(uint32_t range_id, const OperandIndex &index, const Vector &address, uint32_t size, uint32_t operation = 0) {
    MTL_SM50_UAV_ADDRESS found{};
    auto &[first, second, third, fourth] = address;
    found.Operation = operation;
    found.CounterSlot = first && first->kind == Value::Slot && first->add == range_id;
    switch (info.uavMap[range_id].resource_type) {
    case ResourceType::NonApplicable:
    case ResourceType::TextureBuffer:
      if (first && first->kind == Value::Number && first->x && first->y && !first->scale && first->add < first->x &&
          size <= first->x - first->add) {
        found.OwnPixel = 1;
        found.Step = first->x;
        found.Row = first->y;
        found.RowConstant = first->constant;
      }
      break;
    default:
      found.OwnPixel = first == Known{{.x = 1}} && second == Known{{.y = 1}};
    }
    if (!std::holds_alternative<uint32_t>(index))
      found = {};
    auto [entry, added] = addresses.try_emplace(range_id, found);
    auto &all = entry->second;
    if (added)
      return;
    if (all.Operation != found.Operation)
      all.Operation = 0;
    all.CounterSlot &= found.CounterSlot;
    all.OwnPixel &= found.OwnPixel && all.Step == found.Step && all.Row == found.Row && all.RowConstant == found.RowConstant;
  }

  void
  access(const State &state, const auto &inst) {
    auto bytes = [](uint32_t mask) { return 4u * std::bit_width(mask); };
    auto atomic = [&](const auto &dst, const SrcOperand &address, uint32_t operation) {
      if (auto uav = std::get_if<AtomicDstOperandUAV>(&dst))
        add(uav->range_id, uav->index, read(state, address), info.uavMap[uav->range_id].structure_stride ? 1 : 4, operation);
    };
    auto accesses = patterns{
        [&](const InstLoadUAVTyped &load) {
          add(load.src_uav.range_id, load.src_uav.index, read(state, load.src_address), 1);
        },
        [&](const InstStoreUAVTyped &store) {
          add(store.dst.range_id, store.dst.index, read(state, store.src_address), 1);
        },
        [&](const InstLoadRaw &load) {
          auto uav = std::get_if<SrcOperandUAV>(&load.src);
          if (!uav)
            return;
          auto swizzle = uav->read_swizzle;
          const uint32_t written = std::visit([](const auto &dst) { return dst._.mask; }, load.dst);
          uint32_t mask = 0;
          for (uint32_t i = 0; i < 4; i++)
            mask |= (written >> i & 1) << swizzle[i];
          add(uav->range_id, uav->index, read(state, load.src_byte_offset), bytes(mask));
        },
        [&](const InstStoreRaw &store) {
          if (auto uav = std::get_if<AtomicDstOperandUAV>(&store.dst))
            add(uav->range_id, uav->index, read(state, store.dst_byte_offset), bytes(uav->mask));
        },
        [&](const InstLoadStructured &load) {
          if (auto uav = std::get_if<SrcOperandUAV>(&load.src))
            add(uav->range_id, uav->index, read(state, load.src_address), 1);
        },
        [&](const InstStoreStructured &store) {
          if (auto uav = std::get_if<AtomicDstOperandUAV>(&store.dst))
            add(uav->range_id, uav->index, read(state, store.dst_address), 1);
        },
        [&](const InstAtomicBinOp &op) {
          const bool unused = std::holds_alternative<DstOperandSideEffect>(op.dst_original) ||
                              std::holds_alternative<DstOperandNull>(op.dst_original);
          atomic(op.dst, op.dst_address, unused && op.op != AtomicBinaryOp::Xchg ? 1 + uint32_t(op.op) : 0);
        },
        [&](const InstAtomicImmCmpExchange &op) { atomic(op.dst_resource, op.dst_address, 0); },
        /* It can give a slot back that another draw has. */
        [&](const InstAtomicImmDecrement &decrement) { add(decrement.uav.range_id, decrement.uav.index, {}, 1); },
        [](const auto &) {},
    };
    accesses(inst);
  }

  ShaderInfo &info;
  uint32_t position;
};

} // namespace

std::map<uint32_t, MTL_SM50_UAV_ADDRESS>
find_uav_addresses(const std::vector<std::unique_ptr<BasicBlock>> &all_bb, ShaderInfo &info, uint32_t position) {
  if (std::none_of(info.uavMap.begin(), info.uavMap.end(), [](auto &uav) {
        return uav.second.loaded || uav.second.stored || uav.second.atomic;
      }))
    return {};
  /* successors() goes from a call to where it returns, not through the function. */
  if (std::any_of(all_bb.begin(), all_bb.end(), [](auto &bb) { return std::holds_alternative<BasicBlockCall>(bb->target); }))
    return {};
  Reader reader(info, position);
  /* What is known at the start of each block that can run: what each block before it agrees on */
  std::map<const BasicBlock *, State> starts{{all_bb.front().get(), {}}};
  std::vector<const BasicBlock *> changed{all_bb.front().get()};
  /* Known values only ever get lost, so this ends. A shader that needs many turns goes without the classes. */
  for (size_t turns = 16 * all_bb.size(); !changed.empty(); turns--) {
    if (!turns)
      return {};
    auto bb = changed.back();
    changed.pop_back();
    State state = starts[bb];
    reader.run(*bb, state, false);
    for (auto next : successors(*bb)) {
      auto [start, added] = starts.try_emplace(next, state);
      if (added || std::erase_if(start->second, [&](auto &known) {
            auto other = state.find(known.first);
            return other == state.end() || !(other->second == known.second);
          }))
        changed.push_back(next);
    }
  }
  for (auto &[bb, state] : starts)
    reader.run(*bb, state, true);
  return reader.addresses;
}

} // namespace dxmt::dxbc
