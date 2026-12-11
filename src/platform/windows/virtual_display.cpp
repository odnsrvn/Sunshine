/**
 * @file src/platform/windows/virtual_display.cpp
 * @brief One SudoVDA virtual display that Sunshine keeps alive while it runs.
 */
// standard includes
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

// platform includes
#include <dxgi1_6.h>
#include <windows.h>

// local includes
#include "src/logging.h"
#include "utf_utils.h"
#include "virtual_display.h"

// SudoVDA's client header (MIT); it needs <vector> and <windows.h> first.
#include "third-party/sudovda/sudovda.h"

using namespace std::literals;

namespace platf::vdd {
  namespace {
    // A fixed monitor GUID: Windows remembers position and mode per monitor,
    // so the same virtual display comes back the same way every time.
    // {5f1b2c3d-7a6e-4d8b-9c0f-3e2a1b4c5d6e}
    constexpr GUID monitor_guid {0x5f1b2c3d, 0x7a6e, 0x4d8b, {0x9c, 0x0f, 0x3e, 0x2a, 0x1b, 0x4c, 0x5d, 0x6e}};

    struct state_t {
      std::mutex mutex;
      HANDLE device = INVALID_HANDLE_VALUE;
      std::thread pinger;
      std::atomic<bool> stop {false};
      std::atomic<bool> alive {false};  // false once the driver stops answering pings
      unsigned width = 0, height = 0, fps = 0;
      std::string adapter_name, display_name;

      // Runs at process exit, when logging may already be gone: no logging here.
      ~state_t() {
        std::lock_guard lock(mutex);
        if (device != INVALID_HANDLE_VALUE && !display_name.empty()) {
          SUDOVDA::RemoveVirtualDisplay(device, monitor_guid);
        }
        close();
      }

      void close() {
        stop = true;
        if (pinger.joinable()) {
          pinger.join();
        }
        if (device != INVALID_HANDLE_VALUE) {
          CloseHandle(device);
        }
        device = INVALID_HANDLE_VALUE;
        alive = false;
        display_name.clear();
      }

      bool open() {
        if (device != INVALID_HANDLE_VALUE && alive) {
          return true;
        }
        close();

        // A driver seen before can be briefly absent (GPU reset, update): back off up to about 1.2 s.
        // One never seen is simply not installed: one try, one log line.
        static bool seen = false;
        for (auto wait = 20ms; device == INVALID_HANDLE_VALUE; wait *= 2) {
          device = SUDOVDA::OpenDevice(&SUDOVDA::SUVDA_INTERFACE_GUID);
          if (device != INVALID_HANDLE_VALUE || !seen || wait > 320ms) {
            break;
          }
          std::this_thread::sleep_for(wait);
        }
        if (device == INVALID_HANDLE_VALUE) {
          static bool logged = false;
          if (!std::exchange(logged, true)) {
            BOOST_LOG(warning) << "Virtual display: SudoVDA driver not installed"sv;
          }
          return false;
        }
        seen = true;
        if (!SUDOVDA::CheckProtocolCompatible(device)) {
          BOOST_LOG(error) << "Virtual display: SudoVDA driver version is not compatible"sv;
          close();
          return false;
        }

        // Without pings the driver removes the display after its watchdog timeout.
        SUDOVDA::VIRTUAL_DISPLAY_GET_WATCHDOG_OUT watchdog {};
        SUDOVDA::GetWatchdogTimeout(device, watchdog);
        stop = false;
        alive = true;
        if (watchdog.Timeout) {
          const auto interval = std::chrono::milliseconds(watchdog.Timeout * 1000 / 3);
          pinger = std::thread([this, interval, handle = device] {
            int failures = 0;
            while (!stop) {
              failures = SUDOVDA::PingDriver(handle) ? 0 : failures + 1;
              if (failures > 3) {
                BOOST_LOG(warning) << "Virtual display: driver stopped answering; it will be re-created"sv;
                alive = false;
                return;
              }
              for (auto slept = 0ms; slept < interval && !stop; slept += 50ms) {
                std::this_thread::sleep_for(50ms);
              }
            }
          });
        }
        return true;
      }

      void remove_display() {
        if (device != INVALID_HANDLE_VALUE && !display_name.empty()) {
          SUDOVDA::RemoveVirtualDisplay(device, monitor_guid);
          BOOST_LOG(info) << "Virtual display removed: "sv << display_name;
        }
        display_name.clear();
      }

      enum class presence { gone, detached, active };

      // Whether Windows still lists our display, and whether it is part of the desktop.
      presence status() const {
        if (display_name.empty()) {
          return presence::gone;
        }
        DISPLAY_DEVICEW dd {sizeof(dd)};
        const auto name = utf_utils::from_utf8(display_name);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
          if (name == dd.DeviceName) {
            return (dd.StateFlags & DISPLAY_DEVICE_ACTIVE) ? presence::active : presence::detached;
          }
        }
        return presence::gone;
      }

      // Extends the desktop onto the display at the wanted mode (right of the other screens),
      // so Sunshine can capture it. Windows does not attach a new monitor by itself.
      bool attach() {
        const auto name = utf_utils::from_utf8(display_name);
        DEVMODEW mode {};
        mode.dmSize = sizeof(mode);
        mode.dmPelsWidth = width;
        mode.dmPelsHeight = height;
        mode.dmDisplayFrequency = fps;
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
        if (status() != presence::active) {
          mode.dmPosition = {GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN), 0};
          mode.dmFields |= DM_POSITION;
        }
        const auto result = ChangeDisplaySettingsExW(name.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
        ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);  // apply
        for (auto wait = 20ms; status() != presence::active && wait <= 640ms; wait *= 2) {
          std::this_thread::sleep_for(wait);
        }
        if (status() != presence::active) {
          BOOST_LOG(error) << "Virtual display: Windows did not attach "sv << display_name << " (mode change "sv << result << ')';
          return false;
        }
        return true;
      }

      static bool find_adapter(const std::string &description, LUID &luid) {
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
          return false;
        }
        const auto wanted = utf_utils::from_utf8(description);
        bool found = false;
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; !found && factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
          DXGI_ADAPTER_DESC1 desc;
          if (SUCCEEDED(adapter->GetDesc1(&desc)) && wanted == desc.Description) {
            luid = desc.AdapterLuid;
            found = true;
          }
          adapter->Release();
        }
        factory->Release();
        return found;
      }

      // Windows may duplicate the new monitor onto an existing screen (or leave it off) when that
      // is what it remembers for this set of displays. Capture needs its own desktop area:
      // switch to Extend, as Win+P would. Windows remembers that too, so this happens once.
      static void extend() {
        const auto result = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        BOOST_LOG(info) << "Virtual display: switched Windows to Extend ("sv << result << ')';
      }

      std::string create() {
        if (!adapter_name.empty()) {
          LUID luid {};
          if (find_adapter(adapter_name, luid)) {
            SUDOVDA::SetRenderAdapter(device, luid);
          } else {
            BOOST_LOG(warning) << "Virtual display: adapter not found: "sv << adapter_name;
          }
        }

        SUDOVDA::VIRTUAL_DISPLAY_ADD_OUT added {};
        if (!SUDOVDA::AddVirtualDisplay(device, width, height, fps * 1000, monitor_guid, "Veyra 3D", "VEYRA3D0001", added)) {
          BOOST_LOG(error) << "Virtual display: driver refused "sv << width << 'x' << height << '@' << fps;
          return {};
        }

        // Windows needs a moment to attach the new monitor to the desktop.
        wchar_t gdi_name[CCHDEVICENAME] {};
        for (auto wait = 20ms; wait <= 640ms; wait *= 2) {
          if (SUDOVDA::GetAddedDisplayName(added, gdi_name)) {
            break;
          }
          if (wait == 160ms) {
            extend();
          }
          std::this_thread::sleep_for(wait);
        }
        if (!gdi_name[0]) {
          BOOST_LOG(error) << "Virtual display: created, but Windows gave it no name"sv;
          SUDOVDA::RemoveVirtualDisplay(device, monitor_guid);
          return {};
        }
        display_name = utf_utils::to_utf8(gdi_name);
        BOOST_LOG(info) << "Virtual display "sv << display_name << ' ' << width << 'x' << height << '@' << fps;
        return attach() ? display_name : std::string {};
      }
    };

    state_t &state() {
      static state_t s;
      return s;
    }
  }  // namespace

  std::string ensure(unsigned width, unsigned height, unsigned fps, const std::string &adapter_name) {
    auto &s = state();
    std::lock_guard lock(s.mutex);
    if (!s.open()) {
      return {};
    }
    // Keep the display whenever it still exists: re-adding the same monitor right after
    // removing it races Windows. Only a new size or GPU needs a new one.
    if (s.width == width && s.height == height && s.adapter_name == adapter_name && s.status() != state_t::presence::gone) {
      if (s.status() == state_t::presence::active && s.fps == fps) {
        return s.display_name;
      }
      s.fps = fps;
      return s.attach() ? s.display_name : std::string {};
    }
    s.remove_display();
    s.width = width;
    s.height = height;
    s.fps = fps;
    s.adapter_name = adapter_name;
    return s.create();
  }

  void remove() {
    auto &s = state();
    std::lock_guard lock(s.mutex);
    s.remove_display();
  }
}  // namespace platf::vdd
