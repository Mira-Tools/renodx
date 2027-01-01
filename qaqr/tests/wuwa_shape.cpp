// Reads compiled shaders the way the add-on reads the game's and checks which known one each is taken for.
// The files are named after the shader they were built from; wuwa_shape.cjs writes them and says what is expected.
//   wuwa_shape.exe <folder> <expected result: same | other>
#define NOMINMAX
#include <windows.h>

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>

#include "shapes.h"

using namespace mira::wuwa;

static std::vector<uint8_t> Load(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), {}};
}

static Match Identify(std::span<const uint8_t> code) {
  const auto bindings = ReadBindings(code);
  if (!bindings || !Worthwhile(KNOWN, *bindings)) return {};
  const auto shape = ReadShape(code);
  return shape ? Compare(KNOWN, *bindings, *shape) : Match{};
}

int main(int count, char** arguments) {
  if (count < 3) return 2;
  const bool same = std::string_view(arguments[2]) == "same";
  int files = 0, failures = 0, close = 0;
  std::mt19937 random(1);
  // Address space without memory: what is put at the end of the committed part cannot be read past.
  auto* const fence = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_t{64} << 20, MEM_RESERVE, PAGE_NOACCESS));
  for (const auto& entry : std::filesystem::directory_iterator(arguments[1])) {
    if (entry.path().extension() != ".cso") continue;
    ++files;
    const auto code = Load(entry.path());
    const auto match = Identify(code);
    const auto name = entry.path().stem().string();
    uint32_t expected = 0;
    std::from_chars(name.data() + 2, name.data() + 10, expected, 16);
    if (same ? !match.same || match.known->hash != expected : match.same) {
      ++failures;
      const auto bindings = ReadBindings(code);
      const auto shape = ReadShape(code);
      std::printf("%s: %s 0x%08X, constants %.3f, literals %.3f (textures %x samplers %x buffers %x, %zu constants, %zu literals)\n", name.c_str(),
                  match.known == nullptr ? "nothing" : match.same ? "taken for" : "closest", match.known == nullptr ? 0 : match.known->hash, match.constants, match.literals,
                  bindings ? bindings->textures : 0, bindings ? bindings->samplers : 0, bindings ? bindings->buffers : 0, shape ? shape->constants.size() : 0, shape ? shape->literals.size() : 0);
    } else if (!same && match.known != nullptr && match.constants > 0.5f) {
      ++close;
    }
    // Damaged code must be refused, never followed out of its bounds.
    for (int round = 0; round < 40 && code.size() > 64; ++round) {
      auto damaged = code;
      if (round % 4 == 0) damaged.resize(random() % code.size());
      else for (int hit = 0; hit < 1 + round; ++hit) damaged[round % 2 ? 32 + random() % (damaged.size() - 32) : random() % damaged.size()] ^= static_cast<uint8_t>(1u << (random() & 7));
      uint8_t* const end = fence + ((damaged.size() + 4095) & ~size_t{4095});
      VirtualAlloc(fence, static_cast<size_t>(end - fence), MEM_COMMIT, PAGE_READWRITE);
      std::memcpy(end - damaged.size(), damaged.data(), damaged.size());
      (void)Identify({end - damaged.size(), damaged.size()});
      VirtualFree(fence, static_cast<size_t>(end - fence), MEM_DECOMMIT);
    }
  }
  std::printf("%d shaders, %d wrong, %d close but told apart\n", files, failures, close);
  return files == 0 || failures != 0;
}
