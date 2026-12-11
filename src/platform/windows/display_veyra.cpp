/**
 * @file src/platform/windows/display_veyra.cpp
 * @brief Capture backend that streams Veyra's finished stereo frames with zero copies through system memory.
 *
 * Veyra (the parent process) publishes three shared GPU textures and one shared fence:
 *   VeyraStereoFrame0..2  the frames, R8G8B8A8_UNORM, all the same size
 *   VeyraStereoFence      its value is the number of the last finished frame n, stored in texture n % 3
 * Sunshine runs on a virtual display of the same size on the same GPU, so its normal setup
 * (device, encoder, scaling to the client's resolution) applies unchanged; only snapshot() differs.
 * Veyra starts Sunshine as a child process in a kill-on-close job, so these objects never
 * change while this process runs.
 *
 * Compiled as part of display_vram.cpp (included at its end) to share img_d3d_t and
 * texture_lock_helper without moving upstream code; not listed in CMake on its own.
 */
// standard includes
#include <array>
#include <chrono>

// platform includes
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

// local includes
#include "display.h"
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "utf_utils.h"
#include "virtual_display.h"

using namespace std::literals;

namespace platf::dxgi {
  namespace {
    constexpr const wchar_t *frame_names[] {L"VeyraStereoFrame0", L"VeyraStereoFrame1", L"VeyraStereoFrame2"};
    constexpr const wchar_t *fence_name = L"VeyraStereoFence";

    struct shared_t {
      std::array<HANDLE, 3> frames {};
      HANDLE fence = nullptr;
      UINT width = 0, height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      std::string adapter;  // DXGI description of the GPU that owns them
      std::string output;  // a display attached to that GPU, if any (fallback without the virtual display)

      ~shared_t() {
        for (auto h : frames) {
          if (h) {
            CloseHandle(h);
          }
        }
        if (fence) {
          CloseHandle(fence);
        }
      }

      // Find the GPU whose D3D12 device can open Veyra's objects; that is the one Veyra renders on.
      bool open() {
        auto d3d12 = LoadLibraryW(L"d3d12.dll");
        auto create = d3d12 ? (PFN_D3D12_CREATE_DEVICE) GetProcAddress(d3d12, "D3D12CreateDevice") : nullptr;
        IDXGIFactory1 *factory = nullptr;
        if (!create || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
          return false;
        }
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; adapter = nullptr, factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
          ID3D12Device *device = nullptr;
          if (SUCCEEDED(create(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
            bool ok = SUCCEEDED(device->OpenSharedHandleByName(fence_name, GENERIC_ALL, &fence));
            for (int f = 0; ok && f < 3; ++f) {
              ok = SUCCEEDED(device->OpenSharedHandleByName(frame_names[f], GENERIC_ALL, &frames[f]));
            }
            ID3D12Resource *texture = nullptr;
            if (ok && SUCCEEDED(device->OpenSharedHandle(frames[0], IID_PPV_ARGS(&texture)))) {
              const auto desc = texture->GetDesc();
              width = UINT(desc.Width);
              height = desc.Height;
              format = desc.Format;
              DXGI_ADAPTER_DESC1 adapter_desc;
              adapter->GetDesc1(&adapter_desc);
              this->adapter = utf_utils::to_utf8(adapter_desc.Description);
              IDXGIOutput *out = nullptr;
              for (UINT o = 0; output.empty() && adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
                DXGI_OUTPUT_DESC od;
                if (SUCCEEDED(out->GetDesc(&od)) && od.AttachedToDesktop) {
                  output = utf_utils::to_utf8(od.DeviceName);
                }
                out->Release();
              }
              texture->Release();
            }
            device->Release();
          }
          adapter->Release();
          if (width) {
            break;
          }
        }
        factory->Release();
        return width != 0;
      }
    };

    class display_veyra_vram_t: public display_vram_t {
      shared_t shared;
      std::array<texture2d_t, 3> frames;
      ID3D11Fence *fence = nullptr;
      HANDLE frame_ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      uint64_t last_frame = 0;

    public:
      ~display_veyra_vram_t() override {
        if (fence) {
          fence->Release();
        }
        if (frame_ready) {
          CloseHandle(frame_ready);
        }
      }

      int init(const ::video::config_t &config) {
        if (!shared.open()) {
          BOOST_LOG(error) << "Veyra capture: Veyra's stereo output is not running"sv;
          return -1;
        }
        if (shared.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
          BOOST_LOG(error) << "Veyra capture: unexpected frame format "sv << dxgi_format_to_string(shared.format);
          return -1;
        }

        // The virtual display gives Sunshine an output on Veyra's GPU even when no monitor is
        // attached to it. Without the driver, any monitor on that GPU serves the same purpose.
        auto name = vdd::ensure(shared.width, shared.height, config.framerate, shared.adapter);
        if (name.empty() && !shared.output.empty()) {
          BOOST_LOG(warning) << "Veyra capture: no virtual display; using "sv << shared.output;
          name = shared.output;
        }
        if (name.empty() || display_base_t::init(config, name)) {
          return -1;
        }
        // The capture is Veyra's frame, whatever the output's own mode.
        width = width_before_rotation = int(shared.width);
        height = height_before_rotation = int(shared.height);
        display_rotation = DXGI_MODE_ROTATION_IDENTITY;

        ID3D11Device1 *device1 = nullptr;
        ID3D11Device5 *device5 = nullptr;
        bool ok = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device1))) &&
                  SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device5))) &&
                  SUCCEEDED(device5->OpenSharedFence(shared.fence, IID_PPV_ARGS(&fence)));
        for (int f = 0; ok && f < 3; ++f) {
          ok = SUCCEEDED(device1->OpenSharedResource1(shared.frames[f], IID_PPV_ARGS(&frames[f])));
        }
        if (device1) {
          device1->Release();
        }
        if (device5) {
          device5->Release();
        }
        if (!ok) {
          BOOST_LOG(error) << "Veyra capture: could not open Veyra's frames on "sv << shared.adapter;
          return -1;
        }

        capture_format = shared.format;
        last_frame = fence->GetCompletedValue();
        BOOST_LOG(info) << "Veyra capture: "sv << shared.width << 'x' << shared.height << " on "sv << shared.adapter;
        return 0;
      }

      capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool) override {
        // Wait for a frame newer than the last one sent; no new frame is a normal timeout.
        if (fence->GetCompletedValue() <= last_frame) {
          fence->SetEventOnCompletion(last_frame + 1, frame_ready);
          if (WaitForSingleObject(frame_ready, DWORD(timeout.count())) != WAIT_OBJECT_0) {
            return capture_e::timeout;
          }
        }
        const uint64_t frame = fence->GetCompletedValue();
        if (frame == UINT64_MAX) {
          return capture_e::reinit;  // GPU removed
        }
        last_frame = frame;

        std::shared_ptr<platf::img_t> img;
        if (!pull_free_image_cb(img)) {
          return capture_e::interrupted;
        }
        auto d3d_img = std::static_pointer_cast<img_d3d_t>(img);
        d3d_img->blank = false;
        if (complete_img(d3d_img.get(), false)) {
          return capture_e::capture_error;
        }
        texture_lock_helper lock(d3d_img->capture_mutex.get());
        if (!lock.lock()) {
          return capture_e::capture_error;
        }
        // Veyra rewrites this texture three frames later, tens of milliseconds after this copy runs.
        device_ctx->CopyResource(d3d_img->capture_texture.get(), frames[frame % 3].get());
        img_out = img;
        img_out->frame_timestamp = std::chrono::steady_clock::now();
        return capture_e::ok;
      }

      capture_e release_snapshot() override {
        return capture_e::ok;
      }
    };
  }  // namespace

  std::shared_ptr<display_t> veyra_display(const ::video::config_t &config) {
    auto disp = std::make_shared<display_veyra_vram_t>();
    return disp->init(config) ? nullptr : disp;
  }
}  // namespace platf::dxgi
