// Decides whether the Wuthering Waves add-on may touch the picture at all, and finds its shaders again after a
// game update. See qaqr/docs/wuwa-hdr.md.
//
// The picture is only right when the pass that builds the color table and the one that applies it are both
// replaced, and render targets have to be widened before either can be seen. So a game version starts out
// watched: nothing is registered but a look at each new pixel shader. Once both passes have turned up, the add-on
// works from the next start on. A shader whose bytes changed is taken for the known one it equals in shape.hpp.
#pragma once

#if __has_include(<embed/shapes.h>)
#include <embed/shapes.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

#include <include/reshade.hpp>

#include "../../src/mods/shader.hpp"
#include "../../src/mods/swapchain.hpp"
#include "../../src/utils/hash.hpp"

namespace mira::wuwa {

inline constexpr const char* SECTION = "MIRA_WUWA_HDR";

enum class State : int {
  WATCHING = 0,  // both passes have not been seen yet
  READY = 1,     // they have: the add-on works from the next start on
  BLOCKED = 2    // the game never drew a known final pass, and nothing helps but a newer add-on
};

// What was drawn since the last present.
enum Drawn : uint32_t { TABLE = 1, FINAL = 2, FOREIGN = 4 };
inline constexpr uint32_t DOUBT = 30, GIVE_UP = 300;  // frames

struct Session {
  renodx::mods::shader::CustomShaders* shaders = nullptr;
  float* tone_map_type = nullptr;
  std::string game;
  std::filesystem::path folder;  // for unknown shaders, when asked to save them
  bool attached = false, active = false, save = false, companion = false, last = false;
  std::atomic<State> state = State::WATCHING;
  std::atomic_bool settled = false;  // watching has its answer
  std::atomic_bool table = false, output = false;  // seen as pipelines
  std::atomic_uint32_t drawn = 0;

  // The presenting thread's alone.
  bool trusted = false, vanilla = false;
  uint32_t missing = 0, lost = 0;
  float tone_mapping = 0;

  std::mutex mutex;  // everything below
  std::unordered_set<uint64_t> seen;
  std::deque<renodx::mods::shader::CustomShader> adopted;  // registered by address, so none may move
  uint32_t unknown = 0;
};
inline Session session;

inline void Log(reshade::log::level level, const std::string& text) { reshade::log::message(level, ("Mira HDR: " + text).c_str()); }

inline void Remember(State state) {
  session.state = state;
  reshade::set_config_value(nullptr, SECTION, "Game", session.game.c_str());
  reshade::set_config_value(nullptr, SECTION, "State", static_cast<int>(state));
}

// The game's build, and what this add-on knows: either one changing asks the question anew.
inline std::string Identity() {
  const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
  const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
  uint32_t known = 2166136261u;
  for (const auto& named : NAMES) known = (known ^ named.hash) * 16777619u;
  return std::format("{:08X}{:08X}-{:08X}", headers->FileHeader.TimeDateStamp, headers->OptionalHeader.SizeOfImage, known);
}

inline const Named* Find(uint32_t hash) {
  const auto named = std::ranges::find(NAMES, hash, &Named::hash);
  return named == std::end(NAMES) ? nullptr : &*named;
}

inline const char* Describe(Role role) {
  switch (role) {
    case Role::OUTPUT: return "final pass";
    case Role::LUT:    return "color table";
    case Role::UI:     return "interface";
    default:           return "effect";
  }
}

inline void Note(Role role) {
  if (role == Role::LUT) session.table = true;
  if (role == Role::OUTPUT) session.output = true;
  if (session.state != State::WATCHING || !session.table || !session.output || session.settled.exchange(true)) return;
  Remember(State::READY);
  Log(reshade::log::level::info, "the color table and the final pass are known. HDR starts with the next start of the game.");
}

// Gives the game's shader the replacement of the one it equals, before its pipeline is announced.
inline void Adopt(reshade::api::device* device, uint32_t hash, const renodx::mods::shader::CustomShader& source) {
  auto& shader = session.adopted.emplace_back(source);
  shader.crc32 = hash;
  if (!shader.code.empty()) renodx::utils::shader::AddRuntimeReplacement(device, hash, shader.code);
  renodx::utils::command_action::Register(
      renodx::mods::shader::OnCommandAction,
      {.shader_hash = hash, .command_types = renodx::utils::command_action::COMMAND_TYPE_DIRECT_DRAW | renodx::utils::command_action::COMMAND_TYPE_INDIRECT},
      &shader);
}

inline void Unknown(reshade::api::device* device, uint32_t hash, std::span<const uint8_t> code, const Match& match) {
  // Enough of them to tell a changed game from one odd shader.
  if (++session.unknown <= 16) {
    Log(reshade::log::level::warning, std::format("0x{:08X} looks like a final pass but is not known: closest to 0x{:08X}, {:.0f}% of the constants and {:.0f}% of the numbers.", hash, match.known->hash, match.constants * 100, match.literals * 100));
  }
  if (session.save) {
    std::error_code error;
    std::filesystem::create_directories(session.folder, error);
    std::ofstream(session.folder / std::format("0x{:08X}.cso", hash), std::ios::binary).write(reinterpret_cast<const char*>(code.data()), static_cast<std::streamsize>(code.size()));
  }
  if (!session.active) return;
  // Created is not drawn: the picture is only given up once the game really uses it.
  renodx::mods::shader::CustomShader watch{.crc32 = hash};
  watch.on_replace = [](reshade::api::command_list*) { return session.drawn |= Drawn::FOREIGN, false; };
  Adopt(device, hash, watch);
}

inline void Look(reshade::api::device* device, std::span<const uint8_t> code) {
  // Bytes 4 to 19 are the container's own digest, so the many pipelines sharing a shader cost one lookup.
  uint64_t digest[2];
  if (code.size() < 32) return;
  std::memcpy(digest, code.data() + 4, sizeof(digest));
  const uint64_t name = (digest[0] ^ digest[1] * 0x9E3779B97F4A7C15ull) + reinterpret_cast<uintptr_t>(device);
  const std::lock_guard lock(session.mutex);
  if ((digest[0] | digest[1]) != 0 && !session.seen.insert(name).second) return;
  const uint32_t hash = renodx::utils::hash::ComputeCRC32(code.data(), code.size());
  if (const auto* named = Find(hash)) {
    if (named->role == Role::OUTPUT || named->role == Role::LUT) Log(reshade::log::level::info, std::format("0x{:08X}: known {}.", hash, Describe(named->role)));
    return Note(named->role);
  }
  const auto bindings = ReadBindings(code);
  if (!bindings || !Worthwhile(KNOWN, *bindings)) return;
  const auto shape = ReadShape(code);
  if (!shape) return;
  const auto match = Compare(KNOWN, *bindings, *shape);
  if (match.same) {
    const auto source = session.shaders->find(match.known->hash);
    if (source == session.shaders->end()) return;
    Log(reshade::log::level::info, std::format("0x{:08X}: the {} 0x{:08X} under a new name.", hash, Describe(match.known->role), match.known->hash));
    if (session.active) Adopt(device, hash, source->second);
    return Note(match.known->role);
  }
  if (match.known != nullptr && match.known->role == Role::OUTPUT && match.constants >= 0.6f && match.literals >= 0.6f) Unknown(device, hash, code, match);
}

inline bool OnCreatePipeline(reshade::api::device* device, reshade::api::pipeline_layout, uint32_t count, const reshade::api::pipeline_subobject* subobjects) {
  if (session.settled || device->get_api() != reshade::api::device_api::d3d12) return false;
  for (uint32_t index = 0; index < count; ++index) {
    if (subobjects[index].type != reshade::api::pipeline_subobject_type::pixel_shader) continue;
    const auto* shader = static_cast<const reshade::api::shader_desc*>(subobjects[index].data);
    if (shader != nullptr && shader->code != nullptr) Look(device, {static_cast<const uint8_t*>(shader->code), shader->code_size});
  }
  return false;
}

inline void OnInitDevice(reshade::api::device* device) {
  if (device->get_api() != reshade::api::device_api::d3d12) Log(reshade::log::level::info, "only the DirectX 12 shaders of the game are known. The picture stays as it is.");
}

// In compatibility mode RenoDX takes the finished back buffer as its source, so that other add-ons can draw on it
// when a frame is presented: wwmi-dx12 puts the mods' own menus there, in the game's colors. On DirectX 12 the game's
// targets have all been sent to a copy of that buffer, and nothing would be in it. So the copy goes there first.
inline void PutInPlace(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain) {
  if (!renodx::mods::swapchain::UsingSwapchainCompatibilityMode()) return;
  const auto screen = swapchain->get_current_back_buffer();
  reshade::api::resource frame = {0u};
  renodx::utils::resource::GetResourceInfo(screen, [&](const auto& info) { frame = info.clone; });
  if (frame.handle == 0u) return;
  using reshade::api::resource_usage;
  auto* const list = queue->get_immediate_command_list();
  list->barrier(frame, resource_usage::general, resource_usage::copy_source);
  list->barrier(screen, resource_usage::present, resource_usage::copy_dest);
  list->copy_resource(frame, screen);
  list->barrier(screen, resource_usage::copy_dest, resource_usage::present);
  list->barrier(frame, resource_usage::copy_source, resource_usage::general);
  queue->flush_immediate_command_list();
}

// The table is made for the replaced final passes only. While the game draws another one, or a table and none that is
// known, both go by the game's own tone mapping. If that is all it ever draws, the next start leaves it alone.
inline void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  PutInPlace(queue, swapchain);
  const uint32_t drawn = session.drawn.exchange(0);
  if (drawn == 0) {  // a loading screen, or a present of its own that frame generation made
    if (session.vanilla) *session.tone_map_type = 0.f;
    return;
  }
  const bool known = (drawn & Drawn::FINAL) != 0, foreign = (drawn & Drawn::FOREIGN) != 0;
  session.missing = known ? 0 : session.missing + 1;
  const bool vanilla = !known && (foreign || session.missing >= DOUBT);
  if (known) session.trusted = true;
  if (vanilla && !session.vanilla) {
    session.tone_mapping = *session.tone_map_type;
    Log(reshade::log::level::warning, "the game draws a final pass that is not known. Its own tone mapping is used meanwhile.");
  } else if (session.vanilla && known) {
    *session.tone_map_type = session.tone_mapping;
  }
  session.vanilla = vanilla || (session.vanilla && !known);
  if (!session.vanilla) return;
  *session.tone_map_type = 0.f;
  if (session.trusted || session.state == State::BLOCKED || ++session.lost < GIVE_UP) return;
  Remember(State::BLOCKED);
  Log(reshade::log::level::error, "no known final pass was drawn. The next start of the game leaves the picture alone.");
}

// It asks for its events when the device is made, later than this add-on, and would come after the conversion to HDR.
// So RenoDX asks again once the swap chain exists, and is then the last.
inline void OnInitSwapchain(reshade::api::swapchain*, bool) {
  if (std::exchange(session.last, true)) return;
  reshade::unregister_event<reshade::addon_event::present>(renodx::mods::swapchain::OnPresent);
  reshade::register_event<reshade::addon_event::present>(renodx::mods::swapchain::OnPresent);
}

inline bool HasCompanion(const std::filesystem::path& folder) {
  std::error_code error;
  return GetModuleHandleW(L"wwmi_dx12.addon64") != nullptr || std::filesystem::exists(folder / L"wwmi_dx12.addon64", error);
}

inline void DrawStatus(reshade::api::effect_runtime*) {
  ImGui::TextWrapped("%s", session.state == State::READY     ? "The shaders of this game version are known. Restart the game for HDR."
                           : session.state == State::BLOCKED ? "This game version is not supported yet. The picture is the game's own."
                                                             : "Looking for the shaders of this game version. The picture is the game's own.");
}

// Whether the rest of the add-on may be registered. Called once ReShade knows the add-on.
inline bool Attach(HMODULE module, renodx::mods::shader::CustomShaders& shaders, float* tone_map_type) {
  session.shaders = &shaders;
  session.tone_map_type = tone_map_type;
  session.game = Identity();
  char game[64] = "";
  size_t size = sizeof(game);
  int state = 0;
  if (reshade::get_config_value(nullptr, SECTION, "Game", game, &size) && session.game == game && reshade::get_config_value(nullptr, SECTION, "State", state) && state > 0 && state <= 2) {
    session.state = static_cast<State>(state);
  } else {
    Remember(State::WATCHING);
  }
  reshade::get_config_value(nullptr, SECTION, "SaveUnknown", session.save);
  wchar_t path[MAX_PATH] = L"";
  GetModuleFileNameW(module, path, MAX_PATH);
  const auto folder = std::filesystem::path(path).parent_path();
  session.folder = folder / "wuwa-hdr-unknown";
  session.companion = HasCompanion(folder);
  session.active = session.state == State::READY;
  session.settled = session.state == State::BLOCKED && !session.save;
  session.attached = true;
  reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
  reshade::register_event<reshade::addon_event::create_pipeline>(OnCreatePipeline);
  if (session.active) {
    reshade::register_event<reshade::addon_event::present>(OnPresent);
    for (auto& [hash, shader] : shaders) {
      const auto* named = Find(hash);
      if (named == nullptr) continue;
      if (named->role == Role::LUT) shader.on_draw = [](reshade::api::command_list*) { return session.drawn |= Drawn::TABLE, true; };
      if (named->role == Role::OUTPUT) shader.on_draw = [](reshade::api::command_list*) { return session.drawn |= Drawn::FINAL, true; };
    }
    if (session.companion) {
      reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      // Those replacements only fade the interface, and would undo wwmi-dx12's own cut of the UID.
      std::erase_if(shaders, [](const auto& shader) { const auto* named = Find(shader.first); return named != nullptr && named->role == Role::UI; });
    }
  } else {
    reshade::register_overlay("Mira HDR", DrawStatus);
  }
  Log(reshade::log::level::info, std::format("game {}, {}.", session.game, session.active ? session.companion ? "HDR on, next to wwmi-dx12" : "HDR on" : session.state == State::BLOCKED ? "not supported, the picture stays as it is" : "looking for its shaders, the picture stays as it is"));
  return session.active;
}

// Whether that was all there is to take back.
inline bool Detach() {
  if (!session.attached) return false;
  session.attached = false;
  reshade::unregister_event<reshade::addon_event::init_device>(OnInitDevice);
  reshade::unregister_event<reshade::addon_event::create_pipeline>(OnCreatePipeline);
  if (session.active) {
    reshade::unregister_event<reshade::addon_event::present>(OnPresent);
    if (session.companion) reshade::unregister_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
  } else {
    reshade::unregister_overlay("Mira HDR", DrawStatus);
  }
  return !session.active;
}

// Whether the frame must stay in one swap chain buffer, in scRGB, for another add-on to draw into it.
inline bool SharesBackBuffer() { return session.companion; }

}  // namespace mira::wuwa

#else

// Built without qaqr/build.cjs: the add-on as its authors ship it.
namespace mira::wuwa {
inline bool Attach(HMODULE, renodx::mods::shader::CustomShaders&, float*) { return true; }
inline bool Detach() { return false; }
inline bool SharesBackBuffer() { return false; }
}  // namespace mira::wuwa

#endif
