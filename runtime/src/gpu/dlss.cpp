// See dlss.h. DLSS Super Resolution (NVIDIA NGX) upscales the finished picture at flip time, where the plain copy into the
// swapchain would be (vk.cpp). NGX may not read the renderer's own images behind its bookkeeping (page protection,
// layouts), so it gets pictures of their own: the finished frame is copied at flip on the front end (state.cpp) into an
// image made here, in memory the driver's core can export when it asked for that. The motion vectors and the depth are
// written by a compute pass of our own (dlss_mv.comp), which reads the engine's velocity and depth where the post
// effects keep them. The velocity is turned the way DLSS wants it: pixels of this frame's picture, from where the pixel is
// now to where it was, the same walk FINAL of post_hd.cpp does for its blur.
// Nothing here may stop the game: if the library, the extensions or NGX itself are missing, or NGX fails, dlss_present returns
// nothing and the plain copy of vk.cpp runs, as if DLSS were switched off.
#ifdef KZ_NGX_SDK
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#endif
#include "dlss.h"
#include "../port_settings.h"                          // the row DLSS: gfx_now(GFX_DLSS), and what DLSS can do in a run (DLSS_ABSENT ..)
#include <functional>
#include <vector>
#ifdef KZ_NGX_SDK
#include "post.h"                                      // post_dlss_inputs: the depth and velocity of the last frame's effects
#include "memory.h"                                    // post_scale: the engine's velocity is tuned for the post effects' picture
#include "../runtime.h"
#include "util_shaders.inc"
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace rsx {

static const char* const PROJECT_ID = "9e2f1a4b-5c6d-4e7f-8a9b-0c1d2e3f4a5b";

// On Windows NGX goes through the SDK's own static wrapper (nvsdk_ngx_s.lib), the way real games call it. The core's own
// exports are not called by hand: they read more arguments than the header says (the extra ones are the dynamic library's
// own ABI), and the static wrapper does the version handshake with the core that makes the call work. Under Wine the core
// does not start (see below), and the feature DLL is driven through the calls the core would make to it.
static HMODULE ngx_lib_test;                                        // just to see that the core is at all there
static const unsigned long long APP_ID = 0x4B325850;               // what the feature DLL is told it serves
static NVSDK_NGX_FeatureCommonInfo ngx_fci; static wchar_t ngx_dir[MAX_PATH + 8];
static std::wstring exe_dir_of() { wchar_t p[MAX_PATH + 8]; GetModuleFileNameW(nullptr, p, MAX_PATH); wchar_t* e = wcsrchr(p, L'\\'); if (e) *e = 0; return p; }
static void dlss_log(const char* fmt, ...) { char text[1024]; va_list a; va_start(a, fmt); vsnprintf(text, sizeof text, fmt, a); va_end(a); kz_log("%s", text); }
static void ngx_app_log(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) { if (msg) kz_log("ngx: %s", msg); }

// DLSS was chosen for this run when the program started: KZ_DLSS=1, or the row DLSS of the menus (port_settings.txt, read before the instance is made).
// NGX's extensions belong to the instance and the device from their creation, so the row switched on later works at once only in such a run (DLSS_NOW).
bool dlss_on() { static const bool on = [] { const char* e = getenv("KZ_DLSS"); return (e && *e != '0') || gfx_now(GFX_DLSS) != 0; }(); return on; }

// ---- how NGX is reached. On Windows the SDK's own wrapper and the driver's core (nvngx.dll) run the feature, as in every
// game. The core the Linux driver ships for Wine, the one Proton uses, does not get through its start-up there: asked to
// init it answers a failure (0xBAD00002, or 0xBAD0000C out of date through the SDK's wrapper), on the two Protons tried, and
// that is so of a process with nothing else of ours in it. The helper of a DLSS 5 layer for Linux (DLSS5VKLayer) found the
// same and drives the feature DLL the same way, so under Wine the feature DLL
// (nvngx_dlss.dll) is driven directly, through the calls the core itself makes to it. Either way, what the feature needs is
// what it says it needs: it is asked before the instance and the device exist (GetFeature*ExtensionRequirements need nothing
// to exist) and the lists are enabled as they are. NVIDIA's core for Windows asks for the win32 external memory, semaphore and
// fence extensions; the feature DLL asks for the NVX extensions only. A DLL that cannot be loaded, or a card without a
// required extension, leaves KZ_DLSS out of the instance and the device altogether, exactly as if it was never asked for.
static bool direct;                                            // the feature DLL is driven directly: under Wine, unless KZ_DLSS_API=core
static HMODULE feat;                                           // the feature DLL, when it is driven directly
static NVSDK_NGX_Version feat_ver = (NVSDK_NGX_Version)NVSDK_NGX_Version_API;   // the feature DLL's own API version, when it says
static NVSDK_NGX_Result (NVSDK_CONV *ask_inst)(const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
static NVSDK_NGX_Result (NVSDK_CONV *ask_dev)(VkInstance, VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
static NVSDK_NGX_Result (NVSDK_CONV *ask_support)(VkInstance, VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement*);
static NVSDK_NGX_Result (NVSDK_CONV *create1)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
static NVSDK_NGX_Result (NVSDK_CONV *evaluate)(VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
static NVSDK_NGX_Result (NVSDK_CONV *release)(NVSDK_NGX_Handle*);
static NVSDK_NGX_Result (NVSDK_CONV *shutdown1)(VkDevice);

// The feature DLL asks Windows for the name of the program it runs in, and works only when that is the driver's core, which is
// what drives it in a game. Driven directly, the program is kz2.exe: the DLL's one imported call for that name is answered
// the way it expects. The hook touches that DLL's import table only.
static decltype(&GetModuleFileNameW) real_module_name;
static DWORD WINAPI core_module_name(HMODULE module, LPWSTR buf, DWORD size) {
    if (module && module != GetModuleHandleW(nullptr)) return real_module_name(module, buf, size);
    const wchar_t name[] = L"nvngx.dll"; const DWORD n = (DWORD)wcslen(name);
    if (!buf || size <= n) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return size; }
    wcscpy_s(buf, size, name); return n;
}
static bool answer_as_core(HMODULE mod) {
    auto* base = (BYTE*)mod; const auto* dos = (IMAGE_DOS_HEADER*)base; const auto* nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]; if (!dir.VirtualAddress) return false;
    for (auto* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (!imp->OriginalFirstThunk || !imp->FirstThunk) continue;
        auto* name = (IMAGE_THUNK_DATA64*)(base + imp->OriginalFirstThunk); auto* slot = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (; name->u1.AddressOfData; name++, slot++) {
            if (IMAGE_SNAP_BY_ORDINAL64(name->u1.Ordinal)) continue;
            if (strcmp((char*)((IMAGE_IMPORT_BY_NAME*)(base + name->u1.AddressOfData))->Name, "GetModuleFileNameW")) continue;
            DWORD old = 0; if (!VirtualProtect(&slot->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
            auto was = InterlockedExchangePointer((void* volatile*)&slot->u1.Function, (void*)&core_module_name);
            VirtualProtect(&slot->u1.Function, sizeof(void*), old, &old);
            if (was) real_module_name = (decltype(&GetModuleFileNameW))was;
            return true;
        }
    }
    return false;
}

// The parameter block, ours for the direct way: NGX reads every parameter through these calls and writes its own back
struct Value { enum K { NONE, I, F, P } k = NONE; long long i = 0; double f = 0; void* p = nullptr; };
struct Params final : NVSDK_NGX_Parameter {
    std::vector<std::pair<std::string, Value>> v;
    Value* find(const char* n) { if (!n) return nullptr; for (auto& x : v) if (x.first == n) return &x.second; return nullptr; }
    void set(const char* n, Value val) { Value* e = find(n); if (e) *e = val; else v.emplace_back(n, val); }
    void Set(const char* n, unsigned long long x) override { set(n, { Value::I, (long long)x }); }
    void Set(const char* n, float x) override { set(n, { Value::F, 0, x }); }
    void Set(const char* n, double x) override { set(n, { Value::F, 0, x }); }
    void Set(const char* n, unsigned int x) override { set(n, { Value::I, (long long)x }); }
    void Set(const char* n, int x) override { set(n, { Value::I, x }); }
    void Set(const char* n, ID3D11Resource* x) override { set(n, { Value::P, 0, 0, x }); }
    void Set(const char* n, ID3D12Resource* x) override { set(n, { Value::P, 0, 0, x }); }
    void Set(const char* n, void* x) override { set(n, { Value::P, 0, 0, x }); }
    NVSDK_NGX_Result get(const char* n, Value::K want, long long& i, double& f, void*& p) {
        Value* e = find(n); if (!e || e->k == Value::NONE) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        if (want == Value::P) { if (e->k != Value::P) return NVSDK_NGX_Result_FAIL_InvalidParameter; p = e->p; }
        else if (e->k == Value::I) { i = e->i; f = (double)e->i; } else if (e->k == Value::F) { i = (long long)e->f; f = e->f; } else return NVSDK_NGX_Result_FAIL_InvalidParameter;
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result Get(const char* n, unsigned long long* o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::I, i, f, p); *o = (unsigned long long)i; return r; }
    NVSDK_NGX_Result Get(const char* n, float* o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::F, i, f, p); *o = (float)f; return r; }
    NVSDK_NGX_Result Get(const char* n, double* o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::F, i, f, p); *o = f; return r; }
    NVSDK_NGX_Result Get(const char* n, unsigned int* o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::I, i, f, p); *o = (unsigned int)i; return r; }
    NVSDK_NGX_Result Get(const char* n, int* o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::I, i, f, p); *o = (int)i; return r; }
    NVSDK_NGX_Result Get(const char* n, ID3D11Resource** o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::P, i, f, p); *o = (ID3D11Resource*)p; return r; }
    NVSDK_NGX_Result Get(const char* n, ID3D12Resource** o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::P, i, f, p); *o = (ID3D12Resource*)p; return r; }
    NVSDK_NGX_Result Get(const char* n, void** o) const override { long long i; double f; void* p; NVSDK_NGX_Result r = ((Params*)this)->get(n, Value::P, i, f, p); *o = p; return r; }
    void Reset() override { v.clear(); }
};

static std::vector<std::string> req_inst, req_dev; static bool req_ok = false, req_asked = false;
static bool dlss_export = false; static int dlss_bda = 0;       // the images are exportable, and buffer addresses are enabled (1: KHR, 2: EXT), when NGX asked for them
static void dlss_paths() {
    static bool done; if (done) return; done = true;
    SetEnvironmentVariableA("NGX_ENABLE_SIGNATURE_CHECK", "0");         // the core may not be NVIDIA's signed one
    GetModuleFileNameW(nullptr, ngx_dir, MAX_PATH); wchar_t* e = wcsrchr(ngx_dir, L'\\'); if (e) *e = 0; wcscat(ngx_dir, L"\\ngx"); CreateDirectoryW(ngx_dir, nullptr);
}
static NVSDK_NGX_FeatureDiscoveryInfo discovery() {
    NVSDK_NGX_FeatureDiscoveryInfo fdi{}; fdi.SDKVersion = feat_ver; fdi.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    fdi.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id; fdi.Identifier.v.ProjectDesc = { PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0" };
    fdi.ApplicationDataPath = ngx_dir; fdi.FeatureInfo = nullptr; return fdi;
}
// the direct way: the feature DLL (KZ_DLSS_DLL names another one), its calls, and the answer it insists on
static bool feature_load() {
    static bool asked, ok; if (asked) return ok; asked = true;
    const char* way = getenv("KZ_DLSS_DLL"); std::wstring p = exe_dir_of() + L"\\nvngx_dlss.dll";
    if (way && *way) { int n = MultiByteToWideChar(CP_UTF8, 0, way, -1, nullptr, 0); p.assign((size_t)n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, way, -1, p.data(), n); p.resize(n - 1); }
    feat = LoadLibraryW(p.c_str());
    if (!feat) { dlss_log("dlss: %ls is not there (the DLSS feature DLL); DLSS is ignored", p.c_str()); return false; }
    if (!answer_as_core(feat)) dlss_log("dlss: the feature DLL does not ask for its program's name; it may refuse to run");
    auto api_version = (unsigned long long (NVSDK_CONV *)())GetProcAddress(feat, "NVSDK_NGX_GetAPIVersion");
    if (api_version) feat_ver = (NVSDK_NGX_Version)api_version();
    ask_inst = (decltype(ask_inst))GetProcAddress(feat, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");
    ask_dev = (decltype(ask_dev))GetProcAddress(feat, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
    ask_support = (decltype(ask_support))GetProcAddress(feat, "NVSDK_NGX_VULKAN_GetFeatureRequirements");
    ok = ask_inst && ask_dev;
    if (!ok) dlss_log("dlss: the DLSS feature DLL cannot say what it needs; DLSS is ignored");
    return ok;
}
static bool requirements() {                                   // once, before the instance: which way, and what that way needs of it
    if (req_asked) return req_ok; req_asked = true; dlss_paths();
    const char* api = getenv("KZ_DLSS_API");
    direct = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;   // under Wine, where the core dies at start
    if (api) { if (_stricmp(api, "direct") == 0) direct = true; if (_stricmp(api, "core") == 0) direct = false; }
    if (direct) { if (!feature_load()) return false; }
    else { ask_inst = NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements; ask_dev = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements; ask_support = NVSDK_NGX_VULKAN_GetFeatureRequirements; }
    NVSDK_NGX_FeatureDiscoveryInfo fdi = discovery(); u32 n = 0; VkExtensionProperties* p = nullptr;
    NVSDK_NGX_Result r = ask_inst(&fdi, &n, &p);
    if (NVSDK_NGX_FAILED(r) || !p) { dlss_log("dlss: NGX could not be asked what it needs (%d); DLSS is ignored", (int)r); return false; }
    for (u32 k = 0; k < n; k++) req_inst.push_back(p[k].extensionName);
    return req_ok = true;
}

void dlss_instance_ext(std::vector<const char*>& ext) {
    if (!dlss_on() || !requirements()) return;
    for (auto& n : req_inst) ext.push_back(n.c_str());
}

void dlss_device_ext(std::vector<const char*>& ext, const std::function<bool(const char*)>& has) {
    if (!dlss_on() || !requirements()) return;
    NVSDK_NGX_FeatureDiscoveryInfo fdi = discovery(); u32 n = 0; VkExtensionProperties* p = nullptr;
    NVSDK_NGX_Result r = ask_dev(vk.inst, vk.phys, &fdi, &n, &p);
    if (NVSDK_NGX_FAILED(r) || !p) { dlss_log("dlss: NGX could not be asked what it needs on this card (%d); DLSS is ignored", (int)r); return; }
    for (u32 k = 0; k < n; k++) req_dev.push_back(p[k].extensionName);
    std::string miss; for (auto& e : req_dev) if (!has(e.c_str())) { if (!miss.empty()) miss += ", "; miss += e; }
    if (!miss.empty()) { dlss_log("dlss: the driver does not have the extensions NGX needs (missing: %s); DLSS is ignored", miss.c_str()); return; }
    for (auto& e : req_dev) {
        ext.push_back(e.c_str());
        if (e == VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) dlss_export = true;
        if (e == VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) dlss_bda = 1;
        if (e == VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) dlss_bda = 2;
    }
    NVSDK_NGX_FeatureRequirement fr{}; r = ask_support(vk.inst, vk.phys, &fdi, &fr);
    if (NVSDK_NGX_SUCCEED(r)) dlss_log("dlss: NGX says this card %ls (support bits 0x%x)", fr.FeatureSupported ? L"does not fully support the feature" : L"supports the feature", (unsigned)fr.FeatureSupported);
    vk.dlss = true;
}
int dlss_device_address() { return dlss_bda; }

// ---- DLSS-owned images: each in a dedicated allocation of its own. The core that reads through CUDA (the Windows one) needs
// them exportable to it; the Wine core of the Linux driver reads through Vulkan, and its images are ordinary ones.
static Image* dlss_image_create(u32 w, u32 h, VkFormat fmt, VkImageUsageFlags usage) {
    static std::atomic<u32> uid{ 0x40000000 }; auto* i = new Image; i->fmt = fmt; i->w = w; i->h = h; i->aspect = VK_IMAGE_ASPECT_COLOR_BIT; i->uid = uid++;
    VkExternalMemoryImageCreateInfoKHR em{ VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_KHR }; em.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR;
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { w, h, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; ci.pNext = dlss_export ? &em : nullptr;
    VKC(vkCreateImage(vk.dev, &ci, nullptr, &i->i)); VkMemoryRequirements r; vkGetImageMemoryRequirements(vk.dev, i->i, &r);
    u32 type = ~0u; for (int pass = 0; pass < 2 && type == ~0u; pass++) for (u32 k = 0; k < vk.mem.memoryTypeCount; k++) {
        auto f = vk.mem.memoryTypes[k].propertyFlags; if (r.memoryTypeBits >> k & 1 && ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 || pass)) { type = k; break; } }
    if (type == ~0u) { vkDestroyImage(vk.dev, i->i, nullptr); delete i; return nullptr; }
    VkMemoryDedicatedAllocateInfo ded{ VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR }; ded.image = i->i;
    VkExportMemoryAllocateInfoKHR ex{ VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_KHR }; ex.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT_KHR; ex.pNext = &ded;
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO }; ai.pNext = dlss_export ? (void*)&ex : (void*)&ded; ai.allocationSize = r.size; ai.memoryTypeIndex = type;
    VKC(vkAllocateMemory(vk.dev, &ai, nullptr, &i->mem.m)); VKC(vkBindImageMemory(vk.dev, i->i, i->mem.m, 0));
    return i;
}
static void dlss_image_destroy(Image* i) { for (auto& [k, v] : i->views) vkDestroyImageView(vk.dev, v, nullptr); vkDestroyImage(vk.dev, i->i, nullptr); vkFreeMemory(vk.dev, i->mem.m, nullptr); delete i; }
// The images of our own keep their layout where the front end cannot see them (out, the motion vectors, the depth); NGX wants
// them all in VK_IMAGE_LAYOUT_GENERAL, and the one it has drawn in goes to TRANSFER_SRC for the blit and back the frame after
static void to_general(VkCommandBuffer cb, Image* i) {
    if (i->layout == VK_IMAGE_LAYOUT_GENERAL) return;
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT; b.oldLayout = i->layout; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = i->i; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b); i->layout = VK_IMAGE_LAYOUT_GENERAL;
}
// Images and descriptor pools may not go while a batch on the queue still reads them: retired ones wait for the batch that used them to finish
struct Retired { Image* i = nullptr; VkDescriptorPool pool = VK_NULL_HANDLE; u64 batch = 0; };
static std::vector<Retired> retired; static void retire(Image* i, u64 batch) { if (i) retired.push_back({ i, VK_NULL_HANDLE, batch }); }
static void retired_sweep() {
    const u64 done = batch_finished();
    for (size_t k = 0; k < retired.size();) if (retired[k].batch <= done) { if (retired[k].i) dlss_image_destroy(retired[k].i); if (retired[k].pool) vkDestroyDescriptorPool(vk.dev, retired[k].pool, nullptr); retired[k] = retired.back(); retired.pop_back(); } else k++;
}

// ---- the copies, recorded at flip on the front end. The front end stops copying once NGX is known to be gone
static std::atomic<bool> live{ true };
static Image* color_copy; static VkFormat color_fmt; static u32 color_w, color_h;
bool dlss_flip(Image* src, VkRect2D rect) {
    if (!gfx_now(GFX_DLSS) || !vk.dlss || !live) return false;     // the row OFF in the menu: the plain copy, from this frame on
    Image* depth = nullptr, *speed = nullptr; u32 w = 0, h = 0; if (!post_dlss_inputs(depth, speed, w, h)) return false;
    if (!color_copy || color_w != rect.extent.width || color_h != rect.extent.height || color_fmt != src->fmt) {
        image_release(color_copy);
        color_copy = dlss_image_create(rect.extent.width, rect.extent.height, src->fmt, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        color_w = rect.extent.width; color_h = rect.extent.height; color_fmt = src->fmt;
    }
    if (!color_copy) return false;
    // The picture is copied straight from its TRANSFER_SRC state. The velocity and the depth are read in GENERAL by the compute
    // pass; the front end turns them there and back every frame, as it does with the layouts of everything.
    image_use(speed, VK_IMAGE_LAYOUT_GENERAL, false); image_use(depth, VK_IMAGE_LAYOUT_GENERAL, false);
    image_use(color_copy, VK_IMAGE_LAYOUT_GENERAL, true);
    VkImageCopy c{}; c.srcSubresource = c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.extent = { rect.extent.width, rect.extent.height, 1 };
    VkImage si = src->i, di = color_copy->i; cmd_fn([=](VkCommandBuffer cb) { vkCmdCopyImage(cb, si, src->layout, di, VK_IMAGE_LAYOUT_GENERAL, 1, &c); });
    cur->present.dlss = { color_copy, depth, speed, w, h };
    static std::atomic<bool> told_flip{ false }; if (!told_flip.exchange(true)) dlss_log("dlss: the copies are on: the frame %ux%u is upscaled from %ux%u velocity/depth", rect.extent.width, rect.extent.height, w, h);
    return true;
}

// ---- the compute pass that turns the velocity and the depth into DLSS's motion vectors and depth
static VkDescriptorSetLayout mv_layout; static VkPipelineLayout mv_pipe_layout; static VkPipeline mv_pipe;
struct MvKey { Image* speed, *depth, *mv, *dout; bool operator==(const MvKey& o) const { return speed == o.speed && depth == o.depth && mv == o.mv && dout == o.dout; } };
static MvKey mv_key; static VkDescriptorPool mv_pool; static VkDescriptorSet mv_set;
struct MvPush { s32 w, h, sw, sh; float mx, my, kind, unused; };
static void mv_make(MvKey key) {
    if (!mv_layout) {
        VkDescriptorSetLayoutBinding b[5]; for (u32 k = 0; k < 5; k++) b[k] = { k, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; li.bindingCount = 5; li.pBindings = b; VKC(vkCreateDescriptorSetLayout(vk.dev, &li, nullptr, &mv_layout));
        VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(MvPush) }; VkPipelineLayoutCreateInfo pi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; pi.setLayoutCount = 1; pi.pSetLayouts = &mv_layout; pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pc; VKC(vkCreatePipelineLayout(vk.dev, &pi, nullptr, &mv_pipe_layout));
        VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; mi.codeSize = sizeof dlss_mv_comp; mi.pCode = dlss_mv_comp; VkShaderModule m; VKC(vkCreateShaderModule(vk.dev, &mi, nullptr, &m));
        VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO }; ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = m; ci.stage.pName = "main"; ci.layout = mv_pipe_layout; VKC(vkCreateComputePipelines(vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &mv_pipe));
        vkDestroyShaderModule(vk.dev, m, nullptr);
    }
    VkImageView v[5] = { image_view(key.speed, VK_IMAGE_VIEW_TYPE_2D, key.speed->fmt, VK_IMAGE_ASPECT_COLOR_BIT), image_view(key.depth, VK_IMAGE_VIEW_TYPE_2D, key.depth->fmt, VK_IMAGE_ASPECT_COLOR_BIT), image_view(key.mv, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT), image_view(key.dout, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT), nullptr };
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 5 }; VkDescriptorPoolCreateInfo po{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; po.maxSets = 1; po.poolSizeCount = 1; po.pPoolSizes = &ps; VKC(vkCreateDescriptorPool(vk.dev, &po, nullptr, &mv_pool));
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; ai.descriptorPool = mv_pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &mv_layout; VKC(vkAllocateDescriptorSets(vk.dev, &ai, &mv_set));
    VkDescriptorImageInfo ii[5]; VkWriteDescriptorSet w[5]{}; for (u32 k = 0; k < 5; k++) { ii[k] = { VK_NULL_HANDLE, v[k], VK_IMAGE_LAYOUT_GENERAL }; w[k] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_set, k, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[k], nullptr, nullptr }; }
    vkUpdateDescriptorSets(vk.dev, 5, w, 0, nullptr);
    mv_key = key;
}

// ---- NGX itself. Everything here runs on the recorder thread, inside the present of a batch
static bool ready; static NVSDK_NGX_Parameter* params, *cap; static NVSDK_NGX_Handle* feature;
static u32 feat_in_w, feat_in_h, feat_out_w, feat_out_h; static float feat_sharp;
static u32 no_w, no_h, no_ow, no_oh; static bool no_fit = false;      // a size DLSS was not made for or cannot serve: not asked again until the sizes change
static Image* mv_image, *depth_image, *out_image; static bool out_transfer_src;

static bool try_init() {
    if (ready) return true; static bool tried; if (tried) return false; tried = true;   // one attempt, then the plain blit for good
    if (direct) {
        auto populate = (NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Parameter*))GetProcAddress(feat, "NVSDK_NGX_VULKAN_PopulateParameters_Impl");
        create1 = (decltype(create1))GetProcAddress(feat, "NVSDK_NGX_VULKAN_CreateFeature1");
        evaluate = (decltype(evaluate))GetProcAddress(feat, "NVSDK_NGX_VULKAN_EvaluateFeature");
        release = (decltype(release))GetProcAddress(feat, "NVSDK_NGX_VULKAN_ReleaseFeature");
        shutdown1 = (decltype(shutdown1))GetProcAddress(feat, "NVSDK_NGX_VULKAN_Shutdown1");
        using InitExt = NVSDK_NGX_Result (NVSDK_CONV *)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);   // the "snippet" start, as the core calls it
        auto start = (InitExt)GetProcAddress(feat, "NVSDK_NGX_VULKAN_Init_Ext");
        if (!start || !create1 || !evaluate || !release || !shutdown1) { live = false; dlss_log("dlss: the feature DLL lacks a call its core would make to it; DLSS is ignored"); return false; }
        dlss_log("dlss: asking the feature DLL to start on this device (API version %#x)", (unsigned)feat_ver);
        // the DLL's own API version first; the one of the SDK headers next, for a DLL that expects the newer protocol
        NVSDK_NGX_Result r = NVSDK_NGX_Result_FAIL_NotInitialized;
        for (NVSDK_NGX_Version v : { feat_ver, (NVSDK_NGX_Version)NVSDK_NGX_Version_API }) { r = start(APP_ID, ngx_dir, vk.inst, vk.phys, vk.dev, v, nullptr); if (NVSDK_NGX_SUCCEED(r)) break; }
        if (NVSDK_NGX_FAILED(r)) { live = false; dlss_log("dlss: the feature DLL would not start (%d); DLSS is ignored", (int)r); return false; }
        params = new Params;
        if (populate) { cap = new Params; if (NVSDK_NGX_FAILED(populate(cap))) { delete (Params*)cap; cap = nullptr; } }   // NGX's own optimal settings, when the DLL tells them
        ready = true; dlss_log("dlss: NGX ready through the feature DLL%s", cap ? " (its optimal settings are known)" : ""); return true;
    }
    for (auto n : { L"nvngx.dll", L"_nvngx.dll" }) if (!ngx_lib_test) ngx_lib_test = LoadLibraryW(n);
    if (!ngx_lib_test) { live = false; dlss_log("dlss: nvngx.dll is not there (the driver's NGX runtime); DLSS is ignored"); return false; }
    FreeLibrary(ngx_lib_test); ngx_lib_test = nullptr;                               // the wrapper loads the core itself, in its own way
    dlss_paths();
    static wchar_t const* paths[2] = { nullptr, nullptr }; static std::wstring exe_dir;
    { exe_dir.assign(ngx_dir, wcsrchr(ngx_dir, L'\\')); paths[0] = exe_dir.c_str(); }  // nvngx_dlss.dll sits next to the exe
    ngx_fci = {}; ngx_fci.LoggingInfo.LoggingCallback = ngx_app_log; ngx_fci.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
    ngx_fci.PathListInfo.Path = paths; ngx_fci.PathListInfo.Length = 1;
    dlss_log("dlss: asking NGX to start on this device");
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID(PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", ngx_dir, vk.inst, vk.phys, vk.dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, &ngx_fci, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) { live = false; dlss_log("dlss: NGX init failed with %d", (int)r); return false; }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&cap))) cap = nullptr;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&params))) { live = false; dlss_log("dlss: NGX parameters failed with %d", (int)r); return false; }
    create1 = (decltype(create1))NVSDK_NGX_VULKAN_CreateFeature1; evaluate = (decltype(evaluate))NVSDK_NGX_VULKAN_EvaluateFeature_C;
    release = (decltype(release))NVSDK_NGX_VULKAN_ReleaseFeature; shutdown1 = (decltype(shutdown1))NVSDK_NGX_VULKAN_Shutdown1;
    ready = true; dlss_log("dlss: NGX ready (the core loaded and the feature can be made)"); return true;
}

// The velocity's bytes to pixels of the DLSS input: in the FINAL pass of post_hd.cpp the walk reach = (d - 128) * 1120 * S /
// (65536 * N) * (2 * N - 1) is half of it at a picture of 640 x S columns, and the whole walk is one frame's motion. N is 8
// at a scale above 2, 4 otherwise, as there. KZ_DLSS_MVMUL moves every walk; KZ_DLSS_MVSIGN=0 keeps the engine's own sign;
// KZ_DLSS_MVY=1 turns the rows over, if the engine's velocity should be counted from the bottom.
static void mv_scale(u32 in_w, u32 in_h, float& mx, float& my) {
    static const float mul = [] { const char* e = getenv("KZ_DLSS_MVMUL"); return e && *e ? (float)atof(e) : 1.0f; }();
    static const float sign = [] { const char* e = getenv("KZ_DLSS_MVSIGN"); return e && *e == '0' ? 1.0f : -1.0f; }();
    static const float yflip = [] { const char* e = getenv("KZ_DLSS_MVY"); return e && *e == '1' ? -1.0f : 1.0f; }();
    const u32 N = post_scale > 2 ? 8 : 4;
    mx = 2.f * 1120.f * (2 * N - 1) / (65536.f * N) * (float)in_w / 640.f * mul * sign;
    my = 2.f * 629.6f * (2 * N - 1) / (65536.f * N) * (float)in_h / 360.f * mul * sign * yflip;
}


Image* dlss_present(VkCommandBuffer cb, const DlssIn& in, u32 out_w, u32 out_h, u64 batch) {
    if (!try_init()) return nullptr;
    retired_sweep();
    const u32 w = in.color->w, h = in.color->h;
    if (no_fit && no_w == w && no_h == h && no_ow == out_w && no_oh == out_h) return nullptr;
    if (feature && (feat_in_w != w || feat_in_h != h || feat_out_w != out_w || feat_out_h != out_h)) {  // the sizes changed: the feature is made again
        retire(out_image, batch); out_image = nullptr; out_transfer_src = false; release(feature); feature = nullptr;
    }
    if (!feature) {
        if (out_w < w || out_h < h) { no_fit = true; no_w = w; no_h = h; no_ow = out_w; no_oh = out_h; dlss_log("dlss: the picture %ux%u is shown at %ux%u, which is not larger: DLSS has nothing to do at this size, and the plain blit runs", w, h, out_w, out_h); return nullptr; }
        // which preset fits the sizes the engine draws at. With NGX's own optimal settings (the callback among its capability
        // parameters) DLSS is asked for each preset and the one whose optimal render width is nearest wins; without them, the
        // one whose render ratio is nearest. KZ_DLSS_PRESET names one (dlaa, quality, balanced, perf, ultraperf) to have it fixed.
        struct Q { NVSDK_NGX_PerfQuality_Value q; const char* name; float ratio; } const qs[] = { { NVSDK_NGX_PerfQuality_Value_DLAA, "dlaa", 1.f }, { NVSDK_NGX_PerfQuality_Value_MaxQuality, "quality", 1.5f }, { NVSDK_NGX_PerfQuality_Value_Balanced, "balanced", 2.f }, { NVSDK_NGX_PerfQuality_Value_MaxPerf, "perf", 3.f }, { NVSDK_NGX_PerfQuality_Value_UltraPerformance, "ultraperf", 4.f } };
        const char* want = getenv("KZ_DLSS_PRESET"); NVSDK_NGX_PerfQuality_Value chosen = (NVSDK_NGX_PerfQuality_Value)-1; float best = 1e9f; float sharp = 0;
        void* cbfn = nullptr; if (cap) cap->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &cbfn);
        const float ratio = (float)out_w / (float)w;
        for (auto& q : qs) {
            if (!cbfn) { if (want ? _stricmp(want, q.name) == 0 : fabsf(q.ratio - ratio) < best) { best = fabsf(q.ratio - ratio); chosen = q.q; } }
            else {
                cap->Reset(); cap->Set(NVSDK_NGX_Parameter_Width, out_w); cap->Set(NVSDK_NGX_Parameter_Height, out_h); cap->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int)q.q); cap->Set(NVSDK_NGX_Parameter_RTXValue, 0);
                if (((PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback)cbfn)(cap) != NVSDK_NGX_Result_Success) continue;
                u32 ow = 0, oh = 0; cap->Get(NVSDK_NGX_Parameter_OutWidth, &ow); cap->Get(NVSDK_NGX_Parameter_OutHeight, &oh); if (!ow) continue;
                cap->Get(NVSDK_NGX_Parameter_Sharpness, &sharp); dlss_log("dlss: %s: NGX would draw %ux%u for %ux%u", q.name, ow, oh, out_w, out_h);
                const float d = (float)std::abs((long long)ow - (long long)w); if (want ? _stricmp(want, q.name) == 0 : d < best) { best = d; chosen = q.q; }
            }
            if (want && chosen != (NVSDK_NGX_PerfQuality_Value)-1) break;
        }
        if (chosen == (NVSDK_NGX_PerfQuality_Value)-1) { dlss_log("dlss: no preset fits %ux%u into %ux%u; the plain blit runs at this size", w, h, out_w, out_h); no_fit = true; no_w = w; no_h = h; no_ow = out_w; no_oh = out_h; return nullptr; }
        feat_sharp = sharp;
        params->Reset(); params->Set(NVSDK_NGX_Parameter_Width, w); params->Set(NVSDK_NGX_Parameter_Height, h);
        params->Set(NVSDK_NGX_Parameter_OutWidth, out_w); params->Set(NVSDK_NGX_Parameter_OutHeight, out_h);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int)chosen);
        u32 flags = NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;           // LDR after tonemapping, no jitter, no exposure texture of the engine's own
        if (vk.dlss_depth_inverted) flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int)flags);
        params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        dlss_log("dlss: making the feature: %ux%u into %ux%u, preset %d, sharpness %.2f", w, h, out_w, out_h, (int)chosen, feat_sharp);
        NVSDK_NGX_Result r = create1(vk.dev, cb, NVSDK_NGX_Feature_SuperSampling, params, &feature);
        if (NVSDK_NGX_FAILED(r)) { dlss_log("dlss: the feature could not be made (%#x); the plain blit runs at this size", (unsigned)r); feature = nullptr; no_fit = true; no_w = w; no_h = h; no_ow = out_w; no_oh = out_h; return nullptr; }
        feat_in_w = w; feat_in_h = h; feat_out_w = out_w; feat_out_h = out_h;
    }
    if (!feature) return nullptr;

    if (!mv_image || mv_image->w != w || mv_image->h != h) { retire(mv_image, batch); retire(depth_image, batch); out_transfer_src = false;
        mv_image = dlss_image_create(w, h, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        depth_image = dlss_image_create(w, h, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT); }
    if (!out_image || out_image->w != out_w || out_image->h != out_h) { retire(out_image, batch); out_transfer_src = false;
        out_image = dlss_image_create(out_w, out_h, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT); }
    if (!mv_image || !depth_image || !out_image) { dlss_log("dlss: an image of DLSS's own could not be made"); return nullptr; }
    to_general(cb, mv_image); to_general(cb, depth_image);
    if (out_transfer_src) { VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = out_image->i; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b); out_image->layout = VK_IMAGE_LAYOUT_GENERAL; out_transfer_src = false; }
    else to_general(cb, out_image);

    MvKey key{ in.speed, in.depth, mv_image, depth_image };
    if (!(key == mv_key) || !mv_set) { if (mv_pool) retired.push_back({ nullptr, mv_pool, batch }); mv_make(key); }
    float mx, my; mv_scale(w, h, mx, my);
    const MvPush pc{ (s32)w, (s32)h, (s32)in.w, (s32)in.h, mx, my, (in.depth->fmt == VK_FORMAT_R32_SFLOAT ? 1.0f : 0.0f) + (vk.dlss_depth_inverted ? 2.0f : 0.0f), 0 };
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe_layout, 0, 1, &mv_set, 0, nullptr);
    vkCmdPushConstants(cb, mv_pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    { VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); }

    params->Reset();
    params->Set(NVSDK_NGX_Parameter_Width, w); params->Set(NVSDK_NGX_Parameter_Height, h);
    params->Set(NVSDK_NGX_Parameter_OutWidth, out_w); params->Set(NVSDK_NGX_Parameter_OutHeight, out_h);
    // NGX takes Vulkan images only as the SDK's own wrapper of them (NVSDK_NGX_Resource_VK), never as the bare VkImageView
    const VkImageSubresourceRange whole{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    NVSDK_NGX_Resource_VK r_color = NVSDK_NGX_Create_ImageView_Resource_VK(image_view(in.color, VK_IMAGE_VIEW_TYPE_2D, in.color->fmt, VK_IMAGE_ASPECT_COLOR_BIT), in.color->i, whole, in.color->fmt, w, h, false);
    NVSDK_NGX_Resource_VK r_out = NVSDK_NGX_Create_ImageView_Resource_VK(image_view(out_image, VK_IMAGE_VIEW_TYPE_2D, out_image->fmt, VK_IMAGE_ASPECT_COLOR_BIT), out_image->i, whole, out_image->fmt, out_w, out_h, true);
    NVSDK_NGX_Resource_VK r_mv = NVSDK_NGX_Create_ImageView_Resource_VK(image_view(mv_image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT), mv_image->i, whole, VK_FORMAT_R16G16_SFLOAT, w, h, false);
    NVSDK_NGX_Resource_VK r_depth = NVSDK_NGX_Create_ImageView_Resource_VK(image_view(depth_image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT), depth_image->i, whole, VK_FORMAT_R32_SFLOAT, w, h, false);
    params->Set(NVSDK_NGX_Parameter_Color, (void*)&r_color);
    params->Set(NVSDK_NGX_Parameter_Output, (void*)&r_out);
    params->Set(NVSDK_NGX_Parameter_MotionVectors, (void*)&r_mv);
    params->Set(NVSDK_NGX_Parameter_Depth, (void*)&r_depth);
    params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.f); params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.f);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.f); params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.f);   // the walk is already in pixels
    params->Set(NVSDK_NGX_Parameter_Sharpness, 0.f); params->Set(NVSDK_NGX_Parameter_Reset, 0);
    params->Set(NVSDK_NGX_Parameter_TonemapperType, 0);
    params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, 33.333f);     // the engine draws its pictures at 30 a second
    params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.f);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u); params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u); params->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u); params->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u); params->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
    params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, w); params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, h);
    static bool first = true; if (first) dlss_log("dlss: evaluating the first frame");
    NVSDK_NGX_Result r = evaluate(cb, feature, params, nullptr);
    if (NVSDK_NGX_FAILED(r)) { static u32 n; if (++n <= 5) dlss_log("dlss: evaluate failed with %d", (int)r); return nullptr; }
    if (first) { first = false; dlss_log("dlss: the first frame is upscaled; every frame is from here on"); }
    { VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.oldLayout = VK_IMAGE_LAYOUT_GENERAL; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = out_image->i; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b); out_image->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; }
    out_transfer_src = true;
    return out_image;
}

void dlss_init() {}                                                    // NGX is asked for at the first present, on the recorder thread

void dlss_shutdown() {
    if (feature) release(feature); feature = nullptr;
    for (auto& r : retired) { if (r.i) dlss_image_destroy(r.i); if (r.pool) vkDestroyDescriptorPool(vk.dev, r.pool, nullptr); } retired.clear();
    for (Image* i : { color_copy, mv_image, depth_image, out_image }) if (i) dlss_image_destroy(i);
    color_copy = mv_image = depth_image = out_image = nullptr;
    if (params) { if (direct) delete (Params*)params; else NVSDK_NGX_VULKAN_DestroyParameters(params); params = nullptr; }
    if (cap && direct) { delete (Params*)cap; cap = nullptr; }
    if (ready) shutdown1(vk.dev); ready = false;
}
}                                                      // namespace rsx
int dlss_run() { return rsx::vk.dlss ? DLSS_NOW : DLSS_NEXT_START; } // outside rsx, as gpu_integrated is: port_settings.cpp asks
#else                                                  // no NGX SDK at hand: KZ_DLSS does nothing, the plain blit runs
namespace rsx {
bool dlss_on() { return false; }
void dlss_instance_ext(std::vector<const char*>&) {}
void dlss_device_ext(std::vector<const char*>&, const std::function<bool(const char*)>&) {}
int dlss_device_address() { return 0; }
void dlss_init() {}
bool dlss_flip(Image*, VkRect2D) { return false; }
Image* dlss_present(VkCommandBuffer, const DlssIn&, u32, u32, u64) { return nullptr; }
void dlss_shutdown() {}
}
int dlss_run() { return DLSS_ABSENT; }
#endif
