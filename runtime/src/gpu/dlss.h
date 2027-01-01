// DLSS Super Resolution (NVIDIA NGX) upscales the finished picture where it goes to the screen. See dlss.cpp.
#pragma once
#include "vk.h"
#include <functional>
#include <vector>

namespace rsx {
bool dlss_on();                                                 // DLSS was chosen when the program started (KZ_DLSS=1, or the row DLSS in port_settings.txt), so the instance and the device get what NGX needs
int dlss_run();                                                 // DLSS_ABSENT, DLSS_NEXT_START or DLSS_NOW (port_settings.h): what the row DLSS can do in this run
void dlss_instance_ext(std::vector<const char*>& ext);          // before the instance is made
void dlss_device_ext(std::vector<const char*>& ext, const std::function<bool(const char*)>& has); // after the card is chosen, before the device
int dlss_device_address();                                      // 0: nothing, 1: VK_KHR_buffer_device_address, 2: VK_EXT_buffer_device_address: what NGX asked for, switched on at the device
void dlss_init();                                               // after the device
bool dlss_flip(Image* src, VkRect2D rect);                      // front end, at flip: makes the copies of the picture and sets Present::dlss; false: this frame without DLSS
Image* dlss_present(VkCommandBuffer cb, const DlssIn& in, u32 out_w, u32 out_h, u64 batch); // the recorder, in the present: runs DLSS; nullptr: the plain blit
void dlss_shutdown();
}
