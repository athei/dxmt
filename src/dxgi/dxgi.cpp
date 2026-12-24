#include "d3d12_contract.hpp"
#include "dxgi_interfaces.h"
#include "log/log.hpp"
#include "util_env.hpp"
#include "winemetal.h"
#include <mutex>
#include <utility>

namespace dxmt {
Logger Logger::s_instance("dxgi.log");

VendorExtension g_extension_enabled = VendorExtension::None;

#ifdef _WIN32
std::once_flag nvext_init;

/* With the extension the adapter reports NVIDIA's vendor ID, and a game
 * compares the DriverVersion of the display adapter's class key with its
 * minimum for NVIDIA's driver, converted to NVIDIA's numbering only when
 * ProviderName says NVIDIA. Wine writes the version of Apple's GPU and no
 * ProviderName there. Our Wine's win32u writes these values itself each time
 * a process that compatdb.so gives nvext rebuilds its display devices; this
 * covers the key as the process found it, built before dxgi.dll loaded. */
static void SetNvidiaDriverValues() {
  static const WCHAR version[] = L"35.0.15.6094"; /* Wine's for an NVIDIA GPU */
  static const WCHAR provider[] = L"NVIDIA";
  HKEY klass, adapter;
  WCHAR name[256];

  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\Class\\"
                    L"{4d36e968-e325-11ce-bfc1-08002be10318}",
                    0, KEY_ENUMERATE_SUB_KEYS, &klass))
    return;
  for (DWORD i = 0;; i++) {
    DWORD size = ARRAYSIZE(name);
    if (RegEnumKeyExW(klass, i, name, &size, nullptr, nullptr, nullptr,
                      nullptr))
      break;
    if (RegOpenKeyExW(klass, name, 0, KEY_SET_VALUE, &adapter))
      continue;
    RegSetValueExW(adapter, L"DriverVersion", 0, REG_SZ, (const BYTE *)version,
                   sizeof(version));
    RegSetValueExW(adapter, L"ProviderName", 0, REG_SZ, (const BYTE *)provider,
                   sizeof(provider));
    RegCloseKey(adapter);
  }
  RegCloseKey(klass);
}

static void InitializeVendorExtensionNV() {
#ifdef __i386__
  return;
#endif
  /* Without the extension the keys stay as they are: another process in the
   * prefix may have the extension and a game in it may load nvngx.dll through
   * FullPath at any time. nvngx.dll refuses to load in this process anyway. */
  if (env::getEnvVar("DXMT_ENABLE_NVEXT") != "1")
    return;
  HKEY key1 = nullptr, key2 = nullptr, key3 = nullptr;
  auto name1 = L"{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}";
  auto name2 = L"FullPath";
  WCHAR value3[] = L"C:\\Windows\\System32";
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\NVIDIA Corporation\\Global", 0, nullptr, 0,
                      KEY_ALL_ACCESS, nullptr, &key1, nullptr) ||
      RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\ControlSet001\\Services\\nvlddmkm", 0, nullptr,
                      0, KEY_ALL_ACCESS, nullptr, &key2, nullptr) ||
      RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", 0,
                      nullptr, 0, KEY_ALL_ACCESS, nullptr, &key3, nullptr)) {
    goto cleanup;
  }
  {
    DWORD _1 = 1;
    RegSetValueExW(key1, name1, 0, REG_DWORD, (const BYTE *)&_1, sizeof(_1));
    RegSetValueExW(key2, name1, 0, REG_DWORD, (const BYTE *)&_1, sizeof(_1));
    RegSetValueExW(key3, name2, 0, REG_SZ, (const BYTE *)value3, sizeof(value3));
    SetNvidiaDriverValues();
    Logger::info("Vendor extension enabled: NVEXT");
    g_extension_enabled = VendorExtension::Nvidia;
  }
  cleanup:
  if (key1) RegCloseKey(key1);
  if (key2) RegCloseKey(key2);
  if (key3) RegCloseKey(key3);
};

static void InitializeMetalCachePath() {
  if (env::getEnvVar("DXMT_USE_DEFAULT_METAL_CACHE") == "1")
    return;
  // This is the framework cache (mainly for PSOs), not managed by DXMT
  auto metal_cache_path = str::format(env::CacheDir, env::getExeName(), "/com.apple.metal");
  if (!WMTSetMetalShaderCachePath(metal_cache_path.c_str())) {
    Logger::info("Failed to set Metal cache path, fallback to system default");
  }
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason,
                               LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);

  InitializeMetalCachePath();
  std::call_once(nvext_init, InitializeVendorExtensionNV);

  return TRUE;
}

#endif

extern "C" HRESULT __stdcall DXGIGetDebugInterface1(UINT Flags, REFIID riid,
                                                    void **ppDebug) {
#ifdef _WIN32
  // it's a DXMT implementation detail, and Mullion's nvngx.dll and nvapi64.dll ask the same
  if (riid == DXMT_NVEXT_GUID || riid == MTL_CONTRACT_NVEXT_GUID) {
    std::call_once(nvext_init, InitializeVendorExtensionNV);
    return g_extension_enabled == VendorExtension::Nvidia ? S_OK : E_NOINTERFACE;
  }
#endif

  return E_NOINTERFACE;
}

extern "C" HRESULT __stdcall DXGIDeclareAdapterRemovalSupport() {
  static bool enabled = false;

  if (std::exchange(enabled, true))
    return DXGI_ERROR_ALREADY_EXISTS;

  Logger::warn("DXGIDeclareAdapterRemovalSupport: stub");
  return S_OK;
}

} // namespace dxmt