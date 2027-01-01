// Stands in for wwmi-dx12 in wuwa_smoke.cjs: like it, asks for the present event only once the device exists, and then
// draws on the back buffer in the game's own white.
#include <windows.h>

#include <cstdint>

#include <reshade.hpp>

using namespace reshade::api;

static void OnPresent(command_queue* queue, swapchain* swapchain, const rect*, const rect*, uint32_t, const rect*) {
  auto* const device = swapchain->get_device();
  auto* const list = queue->get_immediate_command_list();
  const resource back = swapchain->get_current_back_buffer();
  resource_view target{};
  if (!device->create_resource_view(back, resource_usage::render_target, resource_view_desc(device->get_resource_desc(back).texture.format), &target)) return;
  const float white[4] = {1, 1, 1, 1};
  const rect corner{160, 64, 192, 96};
  list->barrier(back, resource_usage::present, resource_usage::render_target);
  list->clear_render_target_view(target, white, 1, &corner);
  list->barrier(back, resource_usage::render_target, resource_usage::present);
  queue->flush_immediate_command_list();
  queue->wait_idle();
  device->destroy_resource_view(target);
}

static void OnInitDevice(device* device) {
  if (device->get_api() == device_api::d3d12) reshade::register_event<reshade::addon_event::present>(OnPresent);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    if (!reshade::register_addon(module)) return FALSE;
    reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
  } else if (reason == DLL_PROCESS_DETACH) {
    reshade::unregister_addon(module);
  }
  return TRUE;
}
