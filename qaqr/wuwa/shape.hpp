// Reads what a DXIL pixel shader uses straight from its container: the textures and samplers it binds, every
// constant it loads and every number written in it.
//
// RenoDX knows a shader by the CRC of the whole container. That container also describes the full layout of
// each uniform buffer, so a game update that adds one member to a shared buffer renames every shader using it
// although not one instruction changed. What is read here stays the same through such an update.
//
// Only the standard library is used, so that the test compiles it by itself. Nothing is trusted: every read is
// checked, and a shader that does not parse is simply not described.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mira::wuwa {

// Which registers are bound, one bit each, from the small validation part. Rejects nearly every shader before
// any code is read.
struct Bindings {
  uint32_t textures = 0, samplers = 0, buffers = 0;
  bool operator==(const Bindings&) const = default;
};

// Both sorted, without repeats.
struct Shape {
  std::vector<uint32_t> constants;  // buffer << 16 | row << 2 | component
  std::vector<uint32_t> literals;   // bits of the absolute value, without 0, 0.5, 1 and 2
};

enum class Role : uint8_t { OUTPUT, LUT, UI, EFFECT };

// Every shader RenoDX brings a replacement for.
struct Named {
  uint32_t hash;
  Role role;
};

// What one of them reads, as shapes.cjs describes it.
struct Known {
  uint32_t hash;
  Role role;
  Bindings bindings;
  std::span<const uint32_t> constants, literals;
};

namespace detail {

inline uint32_t FourCC(const char* text) {
  uint32_t value;
  std::memcpy(&value, text, 4);
  return value;
}

inline std::optional<uint32_t> Word(std::span<const uint8_t> data, size_t at) {
  if (at > data.size() || data.size() - at < 4) return std::nullopt;
  uint32_t value;
  std::memcpy(&value, data.data() + at, 4);
  return value;
}

inline std::span<const uint8_t> Part(std::span<const uint8_t> container, const char* name) {
  if (Word(container, 0) != FourCC("DXBC")) return {};
  const auto count = Word(container, 28);
  if (!count || *count > 64) return {};
  for (uint32_t index = 0; index < *count; ++index) {
    const auto offset = Word(container, 32 + index * size_t{4});
    if (!offset) return {};
    const auto size = Word(container, size_t{*offset} + 4);
    if (!size || container.size() - *offset - 8 < *size) return {};
    if (Word(container, *offset) == FourCC(name)) return container.subspan(size_t{*offset} + 8, *size);
  }
  return {};
}

// LLVM 3.7 bitcode, the form every DXIL shader has.
class Bits {
 public:
  explicit Bits(std::span<const uint8_t> data) : data_(data), end_(data.size() * 8) {}
  bool failed() const { return failed_; }
  bool done() const { return failed_ || at_ >= end_; }
  size_t at() const { return at_; }
  void seek(size_t at) { at > end_ ? Fail() : void(at_ = at); }

  uint64_t Fixed(uint32_t width) {
    if (width > 64 || end_ - at_ < width) return Fail(), 0;
    uint64_t value = 0;
    for (uint32_t read = 0; read < width;) {
      const uint32_t shift = at_ & 7, take = std::min(8 - shift, width - read);
      value |= uint64_t{(data_[at_ >> 3] >> shift) & ((1u << take) - 1)} << read;
      read += take;
      at_ += take;
    }
    return value;
  }
  uint64_t Variable(uint32_t width) {
    if (width < 2 || width > 32) return Fail(), 0;
    const uint64_t more = 1ull << (width - 1);
    uint64_t value = 0;
    for (uint32_t shift = 0; !failed_; shift += width - 1) {
      if (shift > 63) return Fail(), 0;
      const uint64_t piece = Fixed(width);
      value |= (piece & (more - 1)) << shift;
      if (!(piece & more)) break;
    }
    return value;
  }
  void Align() { seek((at_ + 31) & ~size_t{31}); }
  void Fail() { failed_ = true, at_ = end_; }

 private:
  std::span<const uint8_t> data_;
  size_t at_ = 0, end_;
  bool failed_ = false;
};

struct Operand {
  enum Kind : uint8_t { LITERAL, FIXED, VBR, ARRAY, CHAR6, BLOB } kind;
  uint64_t value;
};
using Abbreviation = std::vector<Operand>;

enum Block : uint32_t { BLOCKINFO = 0, MODULE = 8, CONSTANTS = 11, FUNCTION = 12, TYPES = 17 };

class Module {
 public:
  explicit Module(std::span<const uint8_t> code) : bits_(code) {}

  std::optional<Shape> Read() {
    if (bits_.Fixed(32) != 0xDEC04342) return std::nullopt;
    while (!bits_.done()) {
      if (bits_.Fixed(2) != 1) break;  // padding after the module
      if (!Enter(nullptr)) break;
    }
    if (bits_.failed() || !found_) return std::nullopt;
    for (auto* list : {&shape_.constants, &shape_.literals}) {
      std::ranges::sort(*list);
      list->erase(std::ranges::unique(*list).begin(), list->end());
    }
    return std::move(shape_);
  }

 private:
  enum class TypeKind : uint8_t { OTHER, VOID_TYPE, FLOAT32, INTEGER, FUNCTION_TYPE };
  struct Type {
    TypeKind kind = TypeKind::OTHER;
    std::vector<uint32_t> parts;  // of a function: the result, then the parameters
  };
  // What a value is, as far as this reader cares.
  struct Value {
    enum Kind : uint8_t { OTHER, NUMBER, BUFFER, LOAD } kind = OTHER;
    uint32_t slot = 0, row = 0;
    int64_t number = 0;
    uint32_t type = ~0u;
  };
  struct Scope {
    uint32_t block = ~0u, width = 2;
    std::vector<Abbreviation> abbreviations;
  };

  static bool Handled(uint32_t block) { return block == BLOCKINFO || block == MODULE || block == CONSTANTS || block == FUNCTION || block == TYPES; }

  Abbreviation Define() {
    Abbreviation abbreviation;
    const auto count = bits_.Variable(5);
    for (uint64_t index = 0; index < count && !bits_.failed(); ++index) {
      if (bits_.Fixed(1)) {
        abbreviation.push_back({Operand::LITERAL, bits_.Variable(8)});
        continue;
      }
      const auto encoding = static_cast<uint32_t>(bits_.Fixed(3));
      if (encoding < 1 || encoding > 5) return bits_.Fail(), abbreviation;
      Operand operand{static_cast<Operand::Kind>(encoding), encoding <= 2 ? bits_.Variable(5) : 0};
      if (encoding <= 2 && operand.value == 0) operand = {Operand::LITERAL, 0};
      abbreviation.push_back(operand);
    }
    return abbreviation;
  }

  uint64_t Scalar(const Operand& operand) {
    switch (operand.kind) {
      case Operand::LITERAL: return operand.value;
      case Operand::FIXED:   return bits_.Fixed(static_cast<uint32_t>(operand.value));
      case Operand::VBR:     return bits_.Variable(static_cast<uint32_t>(operand.value));
      case Operand::CHAR6:   return bits_.Fixed(6);
      default:               return bits_.Fail(), 0;
    }
  }

  // The code first, then the operands.
  void Record(uint64_t id, const Scope& scope) {
    record_.clear();
    if (id == 3) {
      record_.push_back(bits_.Variable(6));
      for (auto count = bits_.Variable(6); count > 0 && !bits_.failed(); --count) record_.push_back(bits_.Variable(6));
      return;
    }
    if (id - 4 >= scope.abbreviations.size()) return bits_.Fail();
    const auto& abbreviation = scope.abbreviations[id - 4];
    for (size_t index = 0; index < abbreviation.size() && !bits_.failed(); ++index) {
      const auto& operand = abbreviation[index];
      if (operand.kind == Operand::ARRAY) {
        if (index + 1 >= abbreviation.size()) return bits_.Fail();
        for (auto count = bits_.Variable(6); count > 0 && !bits_.failed(); --count) record_.push_back(Scalar(abbreviation[index + 1]));
        return;
      }
      if (operand.kind == Operand::BLOB) {
        const auto size = bits_.Variable(6);
        bits_.Align();
        if (size > (size_t{1} << 28)) return bits_.Fail();
        bits_.seek(bits_.at() + size * 8);
        bits_.Align();
        return;
      }
      record_.push_back(Scalar(operand));
    }
  }

  // Positioned behind an ENTER_SUBBLOCK. Blocks that tell nothing are stepped over by their length.
  bool Enter(Scope* parent) {
    const auto block = static_cast<uint32_t>(bits_.Variable(8));
    const auto width = static_cast<uint32_t>(bits_.Variable(4));
    bits_.Align();
    const size_t length = bits_.Fixed(32) * 32, start = bits_.at();
    if (bits_.failed() || width < 2 || width > 32) return false;
    if (!Handled(block) || (parent == nullptr && block != MODULE) || ++depth_ > 8) {
      bits_.seek(start + length);
      return !bits_.failed();
    }
    Scope scope{block, width, {}};
    if (const auto shared = shared_.find(block); shared != shared_.end()) scope.abbreviations = shared->second;
    if (block == FUNCTION && !BeginFunction()) return false;
    uint32_t described = ~0u;   // BLOCKINFO: the block whose abbreviations follow
    uint32_t type = ~0u;        // CONSTANTS: the type of the constants that follow
    while (!bits_.done()) {
      const auto id = bits_.Fixed(scope.width);
      if (id == 0) {
        bits_.Align();
        --depth_;
        if (block == FUNCTION) values_.resize(module_values_);
        return !bits_.failed();
      }
      if (id == 1) {
        if (!Enter(&scope)) return false;
        continue;
      }
      if (id == 2) {
        auto abbreviation = Define();
        (block == BLOCKINFO ? shared_[described] : scope.abbreviations).push_back(std::move(abbreviation));
        continue;
      }
      Record(id, scope);
      if (bits_.failed() || record_.empty()) return false;
      if (block == BLOCKINFO && record_[0] == 1 && record_.size() > 1) described = static_cast<uint32_t>(record_[1]);
      if (block == TYPES) ReadType();
      if (block == MODULE) ReadGlobal();
      if (block == CONSTANTS) ReadConstant(&type);
      if (block == FUNCTION && !ReadInstruction()) return false;
      if (values_.size() > (size_t{1} << 20)) return false;
    }
    return false;
  }

  void ReadType() {
    Type type;
    switch (record_[0]) {
      case 1: case 19: return;  // the count, a struct's name
      case 2: type.kind = TypeKind::VOID_TYPE; break;
      case 3: type.kind = TypeKind::FLOAT32; break;
      case 7: type.kind = TypeKind::INTEGER; break;
      case 21:
        type.kind = TypeKind::FUNCTION_TYPE;
        for (size_t index = 2; index < record_.size(); ++index) type.parts.push_back(static_cast<uint32_t>(record_[index]));
        break;
      default: break;
    }
    types_.push_back(std::move(type));
  }

  void ReadGlobal() {
    switch (record_[0]) {
      case 7: case 9: case 14:  // a variable, an alias
        values_.push_back({});
        break;
      case 8:  // a function
        values_.push_back({.type = record_.size() > 1 ? static_cast<uint32_t>(record_[1]) : ~0u});
        if (record_.size() > 3 && record_[3] == 0) bodies_.push_back(values_.back().type);
        break;
      default: break;
    }
  }

  void ReadConstant(uint32_t* type) {
    if (record_[0] == 1) {
      *type = record_.size() > 1 ? static_cast<uint32_t>(record_[1]) : ~0u;
      return;
    }
    const auto kind = *type < types_.size() ? types_[*type].kind : TypeKind::OTHER;
    Value value;
    if (kind == TypeKind::INTEGER && record_[0] == 2) value.kind = Value::NUMBER;
    if (kind == TypeKind::INTEGER && record_[0] == 4 && record_.size() > 1) {
      value.kind = Value::NUMBER;
      const uint64_t raw = record_[1];
      value.number = (raw & 1) ? -static_cast<int64_t>(raw >> 1) : static_cast<int64_t>(raw >> 1);
    }
    if (kind == TypeKind::FLOAT32 && record_[0] == 6 && record_.size() > 1) {
      const uint32_t number = static_cast<uint32_t>(record_[1]) & 0x7FFFFFFF;
      if (number != 0 && number != 0x3F000000 && number != 0x3F800000 && number != 0x40000000) shape_.literals.push_back(number);
    }
    values_.push_back(value);
  }

  bool BeginFunction() {
    if (body_ >= bodies_.size()) return false;
    if (body_ == 0) module_values_ = values_.size();
    const uint32_t type = bodies_[body_++];
    found_ = true;
    const size_t parameters = type < types_.size() && !types_[type].parts.empty() ? types_[type].parts.size() - 1 : 0;
    values_.resize(values_.size() + parameters);
    return true;
  }

  // Operands are written as the distance back from the next value; one that is not defined yet carries its type.
  std::optional<size_t> Operand32(size_t* at) {
    if (*at >= record_.size()) return std::nullopt;
    const uint32_t id = static_cast<uint32_t>(values_.size()) - static_cast<uint32_t>(record_[(*at)++]);
    if (id >= values_.size()) ++*at;
    return id;
  }
  const Value* At(std::optional<size_t> id) const { return id && *id < values_.size() ? &values_[*id] : nullptr; }

  bool ReadInstruction() {
    switch (record_[0]) {
      case 1: case 10: case 11: case 12: case 15: case 24: case 33: case 35: case 36: case 42: case 44: case 45:
        return true;  // blocks, returns, branches, stores, debug locations: no value
      case 26: {      // extractvalue: which component of a loaded row is used
        size_t at = 1;
        const auto* source = At(Operand32(&at));
        if (source != nullptr && source->kind == Value::LOAD && at < record_.size()) {
          if (record_[at] > 3) return false;
          shape_.constants.push_back(source->slot << 16 | source->row << 2 | static_cast<uint32_t>(record_[at]));
        }
        values_.push_back({});
        return true;
      }
      case 34: return ReadCall();
      default: values_.push_back({}); return true;
    }
  }

  bool ReadCall() {
    if (record_.size() < 4) return false;
    size_t at = 3;
    uint32_t type = ~0u;
    const bool typed = (record_[2] >> 15) & 1;
    if (typed) type = static_cast<uint32_t>(record_[at++]);
    const auto* callee = At(Operand32(&at));
    if (!typed && callee != nullptr) type = callee->type;
    if (type >= types_.size() || types_[type].kind != TypeKind::FUNCTION_TYPE || types_[type].parts.empty()) return false;
    std::array<const Value*, 6> arguments{};
    for (auto& argument : arguments) {
      if (at >= record_.size()) break;
      const uint32_t id = static_cast<uint32_t>(values_.size()) - static_cast<uint32_t>(record_[at++]);
      argument = At(id);
    }
    const auto number = [&](size_t index) -> std::optional<int64_t> {
      return arguments[index] != nullptr && arguments[index]->kind == Value::NUMBER ? std::optional{arguments[index]->number} : std::nullopt;
    };
    Value result;
    const auto operation = number(0);
    if (operation == 57 && number(1) == 2) {  // createHandle of a constant buffer
      const auto slot = number(3);
      if (!slot || *slot < 0 || *slot > 0x7FFF) return false;
      result = {.kind = Value::BUFFER, .slot = static_cast<uint32_t>(*slot)};
    } else if (operation == 59 && arguments[1] != nullptr && arguments[1]->kind == Value::BUFFER) {  // cbufferLoadLegacy
      const auto row = number(2);
      if (row && (*row < 0 || *row > 0x3FFF)) return false;
      // A row picked by the shader itself counts as one place of its own.
      result = {.kind = Value::LOAD, .slot = arguments[1]->slot, .row = row ? static_cast<uint32_t>(*row) : 0x3FFFu};
    }
    if (types_[types_[type].parts[0]].kind != TypeKind::VOID_TYPE) values_.push_back(result);
    return true;
  }

  Bits bits_;
  Shape shape_;
  std::vector<uint64_t> record_;
  std::unordered_map<uint32_t, std::vector<Abbreviation>> shared_;
  std::vector<Type> types_;
  std::vector<Value> values_;
  std::vector<uint32_t> bodies_;
  size_t module_values_ = 0, body_ = 0;
  int depth_ = 0;
  bool found_ = false;
};

}  // namespace detail

// Nothing for a shader the known ones cannot be compared with: writable resources, arrays, other register spaces.
inline std::optional<Bindings> ReadBindings(std::span<const uint8_t> container) {
  const auto part = detail::Part(container, "PSV0");
  const auto info = detail::Word(part, 0);
  if (!info || *info > part.size()) return std::nullopt;
  size_t at = 4 + size_t{*info};
  const auto count = detail::Word(part, at), stride = detail::Word(part, at + 4);
  if (!count || !stride || *count > 96 || *stride < 16 || *stride > 64) return std::nullopt;
  at += 8;
  Bindings bindings;
  for (uint32_t index = 0; index < *count; ++index, at += *stride) {
    const auto type = detail::Word(part, at), space = detail::Word(part, at + 4), lower = detail::Word(part, at + 8), upper = detail::Word(part, at + 12);
    if (!type || !space || !lower || !upper || *space != 0 || *upper != *lower || *lower > 31) return std::nullopt;
    if (*type < 1 || *type > 5) return std::nullopt;
    (*type == 1 ? bindings.samplers : *type == 2 ? bindings.buffers : bindings.textures) |= 1u << *lower;
  }
  return bindings;
}

inline std::optional<Shape> ReadShape(std::span<const uint8_t> container) {
  const auto part = detail::Part(container, "DXIL");
  // Program version, size, then the bitcode's own header with the offset counted from that header.
  const auto magic = detail::Word(part, 8), offset = detail::Word(part, 16), size = detail::Word(part, 20);
  if (magic != detail::FourCC("DXIL") || !offset || !size || *offset > part.size() - 8 || *size > part.size() - 8 - *offset) return std::nullopt;
  return detail::Module(part.subspan(8 + size_t{*offset}, *size)).Read();
}

// How much two sorted sets have in common: 1 for equal ones.
inline float Overlap(std::span<const uint32_t> left, std::span<const uint32_t> right) {
  size_t shared = 0;
  for (size_t a = 0, b = 0; a < left.size() && b < right.size();) {
    if (left[a] == right[b]) ++shared, ++a, ++b;
    else left[a] < right[b] ? ++a : ++b;
  }
  const size_t all = left.size() + right.size() - shared;
  return all == 0 ? 1.f : static_cast<float>(shared) / static_cast<float>(all);
}

// Whether the shader is worth reading: it binds exactly what a known one does, or could be a final pass of a kind
// not known yet. Every texture of those has a sampler of its own, and they read at most two buffers.
inline bool LooksFinal(const Bindings& bindings) {
  return std::popcount(bindings.textures) >= 7 && bindings.textures == bindings.samplers && std::popcount(bindings.buffers) <= 2;
}
inline bool Worthwhile(std::span<const Known> table, const Bindings& bindings) {
  return LooksFinal(bindings) || std::ranges::any_of(table, [&](const Known& known) { return known.bindings == bindings; });
}

struct Match {
  const Known* known = nullptr;  // the closest one
  float constants = 0, literals = 0;
  bool same = false;
};

// The same shader reads the very same constants. Its numbers may differ by the few that the replacement's author
// touched, but only for the long shaders, where a handful cannot hide a different one.
inline Match Compare(std::span<const Known> table, const Bindings& bindings, const Shape& shape) {
  Match best;
  for (const auto& known : table) {
    if (known.bindings != bindings && !(known.role == Role::OUTPUT && LooksFinal(bindings))) continue;
    Match match{&known, Overlap(shape.constants, known.constants), Overlap(shape.literals, known.literals)};
    match.same = known.bindings == bindings && match.constants == 1.f && match.literals >= (known.role == Role::OUTPUT || known.role == Role::LUT ? 0.9f : 1.f);
    if (std::pair(match.same, match.constants + match.literals) > std::pair(best.same, best.constants + best.literals)) best = match;
  }
  return best;
}

}  // namespace mira::wuwa
