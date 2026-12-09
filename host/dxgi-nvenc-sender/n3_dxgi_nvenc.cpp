/*
 * n3_dxgi_nvenc.cpp — Native zero-copy Windows DXGI Desktop Duplication ->
 * D3D11 VideoProcessor (GPU scale) -> NVENC H.264 ULL -> TCP [u32 LE len][AU]
 * sender for OpenN3Display / DJI Goggles N3.
 *
 * Eliminates FFmpeg's CPU readback (hwdownload/hwupload_cuda) and stdout pipe,
 * keeping frames 100% on the NVIDIA GPU from desktop capture to H.264 bitstream.
 *
 * License: MIT
 */

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "nvEncodeAPI.h"

namespace {

std::atomic<bool> g_stop{false};

void on_sig(int) {
    g_stop.store(true, std::memory_order_relaxed);
}

BOOL WINAPI on_ctrl(DWORD) {
    g_stop.store(true, std::memory_order_relaxed);
    return TRUE;
}

template <typename T>
void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

bool send_all(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len && !g_stop.load(std::memory_order_relaxed)) {
        int n = send(s, reinterpret_cast<const char*>(data + sent),
                     static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return sent == len;
}

struct Config {
    std::string host = "127.0.0.1";
    int port = 5572;
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int bitrate = 12000000;
    int gop = 120;
    int output_idx = 0;
    double duration_sec = 0.0;
    bool dry_run = false;
    bool probe = false;
    bool self_test = false;
};

struct DxgiNvenc {
    // Capture device (owns desktop output; equals `dev` when display is on NVIDIA GPU)
    ID3D11Device* cap_dev = nullptr;
    ID3D11DeviceContext* cap_ctx = nullptr;
    IDXGIOutputDuplication* dupl = nullptr;
    bool dual_adapter = false;
    ID3D11Texture2D* cap_stage = nullptr; // CPU-read staging on iGPU (Optimus only)
    ID3D11Texture2D* nv_upload = nullptr; // BGRA upload target on NVIDIA GPU (Optimus only)

    // Encode device (always NVIDIA GPU)
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    UINT src_w = 0;
    UINT src_h = 0;

    // D3D11 VideoProcessor for GPU-only BGRA -> NV12 / resize
    ID3D11VideoDevice* vdev = nullptr;
    ID3D11VideoContext* vctx = nullptr;
    ID3D11VideoProcessorEnumerator* vpenum = nullptr;
    ID3D11VideoProcessor* vproc = nullptr;
    ID3D11VideoProcessorOutputView* vp_out_view = nullptr;

    ID3D11Texture2D* enc_tex = nullptr;
    ID3D11Texture2D* vp_in_tex = nullptr;
    DXGI_FORMAT enc_fmt = DXGI_FORMAT_NV12;
    NV_ENC_BUFFER_FORMAT nv_fmt = NV_ENC_BUFFER_FORMAT_NV12;

    HMODULE nv_dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nv{};
    void* enc = nullptr;
    NV_ENC_REGISTERED_PTR reg_res = nullptr;
    NV_ENC_OUTPUT_PTR bitstream = nullptr;

    ~DxgiNvenc() { cleanup(); }

    void cleanup() {
        if (enc && nv.nvEncDestroyEncoder) {
            if (bitstream && nv.nvEncDestroyBitstreamBuffer) {
                nv.nvEncDestroyBitstreamBuffer(enc, bitstream);
                bitstream = nullptr;
            }
            if (reg_res && nv.nvEncUnregisterResource) {
                nv.nvEncUnregisterResource(enc, reg_res);
                reg_res = nullptr;
            }
            nv.nvEncDestroyEncoder(enc);
            enc = nullptr;
        }
        if (nv_dll) {
            FreeLibrary(nv_dll);
            nv_dll = nullptr;
        }
        safe_release(vp_out_view);
        safe_release(vproc);
        safe_release(vpenum);
        safe_release(vctx);
        safe_release(vdev);
        safe_release(vp_in_tex);
        safe_release(enc_tex);
        safe_release(nv_upload);
        safe_release(cap_stage);
        safe_release(dupl);
        if (dual_adapter) {
            safe_release(cap_ctx);
            safe_release(cap_dev);
        } else {
            cap_ctx = nullptr;
            cap_dev = nullptr;
        }
        safe_release(ctx);
        safe_release(dev);
    }

    bool init_dxgi(const Config& cfg) {
        IDXGIFactory1* fac = nullptr;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac));
        if (FAILED(hr) || !fac) {
            std::fprintf(stderr, "CreateDXGIFactory1 failed: 0x%08lx\n", static_cast<unsigned long>(hr));
            return false;
        }

        IDXGIAdapter1* nv_adapter = nullptr;
        IDXGIAdapter1* cap_adapter = nullptr;
        IDXGIOutput1* chosen_output = nullptr;
        LUID nv_luid{};
        LUID cap_luid{};

        // Pass 1: find NVIDIA adapter (and prefer NVIDIA-attached desktop output if present)
        for (UINT ai = 0;; ++ai) {
            IDXGIAdapter1* ad = nullptr;
            if (fac->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            ad->GetDesc1(&desc);
            if (desc.VendorId == 0x10DE && !nv_adapter) {
                nv_adapter = ad;
                nv_adapter->AddRef();
                nv_luid = desc.AdapterLuid;
            }
            if (!chosen_output) {
                IDXGIOutput* out = nullptr;
                if (SUCCEEDED(ad->EnumOutputs(static_cast<UINT>(cfg.output_idx), &out)) && out) {
                    IDXGIOutput1* out1 = nullptr;
                    if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&out1))) && out1) {
                        cap_adapter = ad;
                        cap_adapter->AddRef();
                        cap_luid = desc.AdapterLuid;
                        chosen_output = out1;
                    }
                    out->Release();
                }
            }
            ad->Release();
        }
        fac->Release();

        if (!nv_adapter) {
            safe_release(chosen_output);
            safe_release(cap_adapter);
            std::fprintf(stderr, "No NVIDIA GPU adapter found for NVENC\n");
            return false;
        }
        if (!cfg.self_test && (!cap_adapter || !chosen_output)) {
            safe_release(chosen_output);
            safe_release(cap_adapter);
            safe_release(nv_adapter);
            std::fprintf(stderr, "No desktop output %d found for DXGI Desktop Duplication\n", cfg.output_idx);
            return false;
        }

        D3D_FEATURE_LEVEL fl_in = D3D_FEATURE_LEVEL_11_0;
        D3D_FEATURE_LEVEL fl_out{};
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(
            nv_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            &fl_in, 1, D3D11_SDK_VERSION, &dev, &fl_out, &ctx);
        nv_adapter->Release();
        if (FAILED(hr) || !dev || !ctx) {
            safe_release(chosen_output);
            safe_release(cap_adapter);
            std::fprintf(stderr, "D3D11CreateDevice(NVIDIA) failed: 0x%08lx\n", static_cast<unsigned long>(hr));
            return false;
        }

        if (!cfg.self_test) {
            bool same = (nv_luid.LowPart == cap_luid.LowPart && nv_luid.HighPart == cap_luid.HighPart);
            dual_adapter = !same;
            if (same) {
                cap_dev = dev;
                cap_ctx = ctx;
                cap_adapter->Release();
            } else {
                D3D_FEATURE_LEVEL cfl{};
                hr = D3D11CreateDevice(
                    cap_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                    &fl_in, 1, D3D11_SDK_VERSION, &cap_dev, &cfl, &cap_ctx);
                cap_adapter->Release();
                if (FAILED(hr) || !cap_dev || !cap_ctx) {
                    chosen_output->Release();
                    std::fprintf(stderr, "D3D11CreateDevice(capture iGPU) failed: 0x%08lx\n", static_cast<unsigned long>(hr));
                    return false;
                }
            }

            hr = chosen_output->DuplicateOutput(cap_dev, &dupl);
            if (FAILED(hr) || !dupl) {
                IDXGIOutput5* out5 = nullptr;
                if (SUCCEEDED(chosen_output->QueryInterface(__uuidof(IDXGIOutput5), reinterpret_cast<void**>(&out5))) && out5) {
                    DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                    hr = out5->DuplicateOutput1(cap_dev, 0, 1, fmts, &dupl);
                    out5->Release();
                }
            }
            chosen_output->Release();
            if (FAILED(hr) || !dupl) {
                std::fprintf(stderr, "DuplicateOutput failed: 0x%08lx\n", static_cast<unsigned long>(hr));
                return false;
            }

            DXGI_OUTDUPL_DESC dd{};
            dupl->GetDesc(&dd);
            src_w = dd.ModeDesc.Width;
            src_h = dd.ModeDesc.Height;

            if (dual_adapter) {
                D3D11_TEXTURE2D_DESC sd{};
                sd.Width = src_w;
                sd.Height = src_h;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sd.SampleDesc.Count = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(cap_dev->CreateTexture2D(&sd, nullptr, &cap_stage)) || !cap_stage) {
                    std::fprintf(stderr, "CreateTexture2D(cap_stage) failed\n");
                    return false;
                }
                D3D11_TEXTURE2D_DESC ud{};
                ud.Width = src_w;
                ud.Height = src_h;
                ud.MipLevels = 1;
                ud.ArraySize = 1;
                ud.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                ud.SampleDesc.Count = 1;
                ud.Usage = D3D11_USAGE_DEFAULT;
                ud.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(dev->CreateTexture2D(&ud, nullptr, &nv_upload)) || !nv_upload) {
                    std::fprintf(stderr, "CreateTexture2D(nv_upload) failed\n");
                    return false;
                }
            }
        } else {
            safe_release(chosen_output);
            safe_release(cap_adapter);
            src_w = static_cast<UINT>(cfg.width);
            src_h = static_cast<UINT>(cfg.height);
        }

        // Create GPU-only VideoProcessor to convert BGRA desktop -> NV12 target resolution
        hr = dev->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&vdev));
        if (SUCCEEDED(hr) && vdev) {
            hr = ctx->QueryInterface(__uuidof(ID3D11VideoContext), reinterpret_cast<void**>(&vctx));
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(cfg.width);
        td.Height = static_cast<UINT>(cfg.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        if (vdev && vctx) {
            enc_fmt = DXGI_FORMAT_NV12;
            nv_fmt = NV_ENC_BUFFER_FORMAT_NV12;
            td.Format = enc_fmt;
            hr = dev->CreateTexture2D(&td, nullptr, &enc_tex);
            if (SUCCEEDED(hr) && enc_tex) {
                D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
                cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                cd.InputWidth = src_w;
                cd.InputHeight = src_h;
                cd.OutputWidth = static_cast<UINT>(cfg.width);
                cd.OutputHeight = static_cast<UINT>(cfg.height);
                cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
                if (SUCCEEDED(vdev->CreateVideoProcessorEnumerator(&cd, &vpenum)) &&
                    SUCCEEDED(vdev->CreateVideoProcessor(vpenum, 0, &vproc))) {
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    if (FAILED(vdev->CreateVideoProcessorOutputView(enc_tex, vpenum, &ovd, &vp_out_view))) {
                        safe_release(vp_out_view);
                    }
                }
            }
        }

        // Fallback to direct BGRA CopyResource if VideoProcessor unavailable & same size
        if (!vp_out_view) {
            safe_release(vproc);
            safe_release(vpenum);
            safe_release(enc_tex);
            if (src_w != static_cast<UINT>(cfg.width) || src_h != static_cast<UINT>(cfg.height)) {
                std::fprintf(stderr, "D3D11 VideoProcessor unavailable for %ux%u -> %dx%d scaling\n",
                             src_w, src_h, cfg.width, cfg.height);
                return false;
            }
            enc_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            nv_fmt = NV_ENC_BUFFER_FORMAT_ARGB;
            td.Format = enc_fmt;
            hr = dev->CreateTexture2D(&td, nullptr, &enc_tex);
            if (FAILED(hr) || !enc_tex) {
                std::fprintf(stderr, "CreateTexture2D(BGRA) failed: 0x%08lx\n", static_cast<unsigned long>(hr));
                return false;
            }
        }
        return true;
    }

    bool init_nvenc(const Config& cfg) {
        nv_dll = LoadLibraryA("nvEncodeAPI64.dll");
        if (!nv_dll) {
            std::fprintf(stderr, "LoadLibraryA(nvEncodeAPI64.dll) failed\n");
            return false;
        }

        using FnCreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        auto create_inst = reinterpret_cast<FnCreateInstance>(
            GetProcAddress(nv_dll, "NvEncodeAPICreateInstance"));
        if (!create_inst) {
            std::fprintf(stderr, "NvEncodeAPICreateInstance not found\n");
            return false;
        }

        std::memset(&nv, 0, sizeof(nv));
        nv.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVENCSTATUS st = create_inst(&nv);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "NvEncodeAPICreateInstance failed: %d\n", static_cast<int>(st));
            return false;
        }

        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_p{};
        open_p.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open_p.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open_p.device = dev;
        open_p.apiVersion = NVENCAPI_VERSION;
        st = nv.nvEncOpenEncodeSessionEx(&open_p, &enc);
        if (st != NV_ENC_SUCCESS || !enc) {
            std::fprintf(stderr, "nvEncOpenEncodeSessionEx failed: %d\n", static_cast<int>(st));
            return false;
        }

        NV_ENC_PRESET_CONFIG preset_cfg{};
        preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
        preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
        st = nv.nvEncGetEncodePresetConfigEx(
            enc, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P1_GUID,
            NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset_cfg);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncGetEncodePresetConfigEx failed: %d\n", static_cast<int>(st));
            return false;
        }

        NV_ENC_CONFIG enc_cfg = preset_cfg.presetCfg;
        enc_cfg.version = NV_ENC_CONFIG_VER;
        enc_cfg.gopLength = static_cast<uint32_t>(cfg.gop);
        enc_cfg.frameIntervalP = 1; // IPPP only, zero B-frames
        enc_cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        enc_cfg.rcParams.averageBitRate = static_cast<uint32_t>(cfg.bitrate);
        enc_cfg.rcParams.maxBitRate = static_cast<uint32_t>(cfg.bitrate);
        enc_cfg.rcParams.vbvBufferSize = static_cast<uint32_t>(cfg.bitrate / cfg.fps);
        enc_cfg.rcParams.vbvInitialDelay = enc_cfg.rcParams.vbvBufferSize;
        enc_cfg.rcParams.lowDelayKeyFrameScale = 1;
        enc_cfg.encodeCodecConfig.h264Config.idrPeriod = static_cast<uint32_t>(cfg.gop);
        enc_cfg.encodeCodecConfig.h264Config.outputAUD = 1;
        enc_cfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
        enc_cfg.encodeCodecConfig.h264Config.disableSPSPPS = 0;

        NV_ENC_INITIALIZE_PARAMS init_p{};
        init_p.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init_p.encodeGUID = NV_ENC_CODEC_H264_GUID;
        init_p.presetGUID = NV_ENC_PRESET_P1_GUID;
        init_p.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        init_p.encodeWidth = static_cast<uint32_t>(cfg.width);
        init_p.encodeHeight = static_cast<uint32_t>(cfg.height);
        init_p.darWidth = static_cast<uint32_t>(cfg.width);
        init_p.darHeight = static_cast<uint32_t>(cfg.height);
        init_p.frameRateNum = static_cast<uint32_t>(cfg.fps);
        init_p.frameRateDen = 1;
        init_p.enablePTD = 1;
        init_p.encodeConfig = &enc_cfg;

        st = nv.nvEncInitializeEncoder(enc, &init_p);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncInitializeEncoder failed: %d\n", static_cast<int>(st));
            return false;
        }

        NV_ENC_REGISTER_RESOURCE rr{};
        rr.version = NV_ENC_REGISTER_RESOURCE_VER;
        rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        rr.width = static_cast<uint32_t>(cfg.width);
        rr.height = static_cast<uint32_t>(cfg.height);
        rr.resourceToRegister = enc_tex;
        rr.bufferFormat = nv_fmt;
        rr.bufferUsage = NV_ENC_INPUT_IMAGE;
        st = nv.nvEncRegisterResource(enc, &rr);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncRegisterResource failed: %d\n", static_cast<int>(st));
            return false;
        }
        reg_res = rr.registeredResource;

        NV_ENC_CREATE_BITSTREAM_BUFFER cb{};
        cb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        st = nv.nvEncCreateBitstreamBuffer(enc, &cb);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncCreateBitstreamBuffer failed: %d\n", static_cast<int>(st));
            return false;
        }
        bitstream = cb.bitstreamBuffer;
        return true;
    }

    bool convert_to_enc_tex(ID3D11Texture2D* desktop_tex) {
        ID3D11Texture2D* nv_src = desktop_tex;
        if (dual_adapter) {
            cap_ctx->CopyResource(cap_stage, desktop_tex);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(cap_ctx->Map(cap_stage, 0, D3D11_MAP_READ, 0, &mapped))) {
                return false;
            }
            ctx->UpdateSubresource(nv_upload, 0, nullptr, mapped.pData, mapped.RowPitch, 0);
            cap_ctx->Unmap(cap_stage, 0);
            nv_src = nv_upload;
        }

        if (vp_out_view && vdev && vctx && vpenum && vproc) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = 0;
            ID3D11Texture2D* src_for_vp = nv_src;
            ID3D11VideoProcessorInputView* in_view = nullptr;
            HRESULT hr_iv = vdev->CreateVideoProcessorInputView(src_for_vp, vpenum, &ivd, &in_view);
            if (FAILED(hr_iv) || !in_view) {
                // Some DXGI desktop textures lack VideoProcessor bind flags; copy VRAM->VRAM once
                if (!vp_in_tex) {
                    D3D11_TEXTURE2D_DESC d{};
                    nv_src->GetDesc(&d);
                    d.Usage = D3D11_USAGE_DEFAULT;
                    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    d.CPUAccessFlags = 0;
                    d.MiscFlags = 0;
                    if (FAILED(dev->CreateTexture2D(&d, nullptr, &vp_in_tex)) || !vp_in_tex) {
                        return false;
                    }
                }
                ctx->CopyResource(vp_in_tex, nv_src);
                hr_iv = vdev->CreateVideoProcessorInputView(vp_in_tex, vpenum, &ivd, &in_view);
                if (FAILED(hr_iv) || !in_view) {
                    std::fprintf(stderr, "CreateVideoProcessorInputView failed: 0x%08lx\n", static_cast<unsigned long>(hr_iv));
                    return false;
                }
            }
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = in_view;
            HRESULT hr = vctx->VideoProcessorBlt(vproc, vp_out_view, 0, 1, &stream);
            in_view->Release();
            if (FAILED(hr)) {
                std::fprintf(stderr, "VideoProcessorBlt failed: 0x%08lx\n", static_cast<unsigned long>(hr));
                return false;
            }
            return true;
        }
        ctx->CopyResource(enc_tex, nv_src);
        return true;
    }
};

bool parse_args(int argc, char** argv, Config& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](std::string& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--probe") {
            cfg.probe = true;
        } else if (a == "--self-test") {
            cfg.self_test = true;
        } else if (a == "--dry-run") {
            cfg.dry_run = true;
        } else if (a == "--host" && next(v)) {
            cfg.host = v;
        } else if (a == "--port" && next(v)) {
            cfg.port = std::atoi(v.c_str());
        } else if (a == "--width" && next(v)) {
            cfg.width = std::atoi(v.c_str());
        } else if (a == "--height" && next(v)) {
            cfg.height = std::atoi(v.c_str());
        } else if (a == "--fps" && next(v)) {
            cfg.fps = std::atoi(v.c_str());
        } else if (a == "--bitrate" && next(v)) {
            cfg.bitrate = std::atoi(v.c_str());
        } else if (a == "--gop" && next(v)) {
            cfg.gop = std::atoi(v.c_str());
        } else if (a == "--output" && next(v)) {
            cfg.output_idx = std::atoi(v.c_str());
        } else if (a == "--duration" && next(v)) {
            cfg.duration_sec = std::atof(v.c_str());
        } else {
            std::fprintf(stderr, "Unknown or incomplete argument: %s\n", a.c_str());
            return false;
        }
    }
    return cfg.port >= 1 && cfg.port <= 65535 && cfg.width >= 320 && cfg.height >= 240 && cfg.fps >= 15;
}

} // namespace

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    Config cfg;
    if (!parse_args(argc, argv, cfg)) {
        return 2;
    }

    DxgiNvenc pipe;
    if (!pipe.init_dxgi(cfg) || !pipe.init_nvenc(cfg)) {
        return 3;
    }

    if (cfg.probe) {
        std::printf("PROBE_OK src=%ux%u mode=%s fmt=%s\n",
                    pipe.src_w, pipe.src_h,
                    pipe.dual_adapter ? "optimus_dual" : "dgpu_zerocopy",
                    pipe.nv_fmt == NV_ENC_BUFFER_FORMAT_NV12 ? "NV12_VP" : "BGRA_DIRECT");
        std::fflush(stdout);
        return 0;
    }

    if (cfg.self_test) {
        // Create a synthetic 1920x1080 BGRA D3D11 texture on GPU, convert via VideoProcessor,
        // and encode 60 frames with NVENC ULL to verify zero-copy GPU encode end-to-end.
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = static_cast<UINT>(cfg.width);
        sd.Height = static_cast<UINT>(cfg.height);
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* syn_tex = nullptr;
        if (FAILED(pipe.dev->CreateTexture2D(&sd, nullptr, &syn_tex)) || !syn_tex) {
            std::fprintf(stderr, "self-test CreateTexture2D failed\n");
            return 6;
        }
        using clock = std::chrono::steady_clock;
        auto t0 = clock::now();
        int ok_frames = 0;
        int idrs = 0;
        uint32_t first_len = 0;
        bool has_aud = false;
        for (int i = 0; i < 60; ++i) {
            if (!pipe.convert_to_enc_tex(syn_tex)) {
                std::fprintf(stderr, "self-test convert_to_enc_tex failed\n");
                syn_tex->Release();
                return 6;
            }
            NV_ENC_MAP_INPUT_RESOURCE mr{};
            mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
            mr.registeredResource = pipe.reg_res;
            if (pipe.nv.nvEncMapInputResource(pipe.enc, &mr) != NV_ENC_SUCCESS) return 6;
            NV_ENC_PIC_PARAMS pic{};
            pic.version = NV_ENC_PIC_PARAMS_VER;
            pic.inputWidth = static_cast<uint32_t>(cfg.width);
            pic.inputHeight = static_cast<uint32_t>(cfg.height);
            pic.inputBuffer = mr.mappedResource;
            pic.bufferFmt = mr.mappedBufferFmt;
            pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
            pic.outputBitstream = pipe.bitstream;
            pic.inputTimeStamp = static_cast<uint64_t>(i);
            if (i == 0) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            NVENCSTATUS st = pipe.nv.nvEncEncodePicture(pipe.enc, &pic);
            pipe.nv.nvEncUnmapInputResource(pipe.enc, mr.mappedResource);
            if (st != NV_ENC_SUCCESS) return 6;
            NV_ENC_LOCK_BITSTREAM lb{};
            lb.version = NV_ENC_LOCK_BITSTREAM_VER;
            lb.outputBitstream = pipe.bitstream;
            if (pipe.nv.nvEncLockBitstream(pipe.enc, &lb) != NV_ENC_SUCCESS) return 6;
            if (i == 0) {
                first_len = lb.bitstreamSizeInBytes;
                const auto* p = static_cast<const uint8_t*>(lb.bitstreamBufferPtr);
                has_aud = (first_len >= 5 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1 && p[4] == 9);
            }
            if (lb.pictureType == NV_ENC_PIC_TYPE_IDR) idrs++;
            pipe.nv.nvEncUnlockBitstream(pipe.enc, pipe.bitstream);
            ok_frames++;
        }
        double total_ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        syn_tex->Release();
        std::printf("SELF_TEST_OK frames=%d idr=%d first_au=%uB aud=%d avg_enc_ms=%.2f fmt=%s\n",
                    ok_frames, idrs, first_len, has_aud ? 1 : 0, total_ms / ok_frames,
                    pipe.nv_fmt == NV_ENC_BUFFER_FORMAT_NV12 ? "NV12_VP" : "BGRA_DIRECT");
        return 0;
    }

    SOCKET sock = INVALID_SOCKET;
    WSADATA wsa{};
    if (!cfg.dry_run) {
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            std::fprintf(stderr, "WSAStartup failed\n");
            return 4;
        }
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        std::string port_str = std::to_string(cfg.port);
        if (getaddrinfo(cfg.host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
            std::fprintf(stderr, "getaddrinfo(%s:%d) failed\n", cfg.host.c_str(), cfg.port);
            WSACleanup();
            return 4;
        }
        sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock == INVALID_SOCKET || connect(sock, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0) {
            std::fprintf(stderr, "TCP connect(%s:%d) failed: %d\n", cfg.host.c_str(), cfg.port, WSAGetLastError());
            freeaddrinfo(res);
            if (sock != INVALID_SOCKET) closesocket(sock);
            WSACleanup();
            return 5;
        }
        freeaddrinfo(res);
        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    }

    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    auto win_t0 = t0;
    uint64_t frames = 0;
    uint64_t idrs = 0;
    uint64_t win_frames = 0;
    uint64_t win_bytes = 0;
    bool have_frame = false;
    const UINT frame_timeout_ms = static_cast<UINT>(1000 / cfg.fps);

    while (!g_stop.load(std::memory_order_relaxed)) {
        if (cfg.duration_sec > 0.0) {
            double elapsed = std::chrono::duration<double>(clock::now() - t0).count();
            if (elapsed >= cfg.duration_sec) break;
        }

        DXGI_OUTDUPL_FRAME_INFO fi{};
        IDXGIResource* desk_res = nullptr;
        HRESULT hr = pipe.dupl->AcquireNextFrame(frame_timeout_ms, &fi, &desk_res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (!have_frame) continue;
        } else if (hr == DXGI_ERROR_ACCESS_LOST) {
            std::fprintf(stderr, "DXGI_ERROR_ACCESS_LOST (desktop mode changed)\n");
            break;
        } else if (FAILED(hr)) {
            std::fprintf(stderr, "AcquireNextFrame failed: 0x%08lx\n", static_cast<unsigned long>(hr));
            break;
        } else {
            ID3D11Texture2D* desk_tex = nullptr;
            if (SUCCEEDED(desk_res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&desk_tex))) && desk_tex) {
                if (pipe.convert_to_enc_tex(desk_tex)) {
                    have_frame = true;
                }
                desk_tex->Release();
            }
            desk_res->Release();
            pipe.dupl->ReleaseFrame();
            if (!have_frame) continue;
        }

        NV_ENC_MAP_INPUT_RESOURCE mr{};
        mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mr.registeredResource = pipe.reg_res;
        if (pipe.nv.nvEncMapInputResource(pipe.enc, &mr) != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncMapInputResource failed\n");
            break;
        }

        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputWidth = static_cast<uint32_t>(cfg.width);
        pic.inputHeight = static_cast<uint32_t>(cfg.height);
        pic.inputBuffer = mr.mappedResource;
        pic.bufferFmt = mr.mappedBufferFmt;
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic.outputBitstream = pipe.bitstream;
        pic.inputTimeStamp = frames;
        if (frames == 0) {
            pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        }

        NVENCSTATUS st = pipe.nv.nvEncEncodePicture(pipe.enc, &pic);
        pipe.nv.nvEncUnmapInputResource(pipe.enc, mr.mappedResource);
        if (st != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncEncodePicture failed: %d\n", static_cast<int>(st));
            break;
        }

        NV_ENC_LOCK_BITSTREAM lb{};
        lb.version = NV_ENC_LOCK_BITSTREAM_VER;
        lb.outputBitstream = pipe.bitstream;
        if (pipe.nv.nvEncLockBitstream(pipe.enc, &lb) != NV_ENC_SUCCESS) {
            std::fprintf(stderr, "nvEncLockBitstream failed\n");
            break;
        }

        const uint32_t au_len = lb.bitstreamSizeInBytes;
        const bool is_idr = (lb.pictureType == NV_ENC_PIC_TYPE_IDR);
        double send_ms = 0.0;
        bool send_ok = true;

        if (!cfg.dry_run && au_len > 0) {
            uint8_t hdr[4] = {
                static_cast<uint8_t>(au_len & 0xFFu),
                static_cast<uint8_t>((au_len >> 8) & 0xFFu),
                static_cast<uint8_t>((au_len >> 16) & 0xFFu),
                static_cast<uint8_t>((au_len >> 24) & 0xFFu),
            };
            auto ts0 = clock::now();
            send_ok = send_all(sock, hdr, 4) &&
                      send_all(sock, static_cast<const uint8_t*>(lb.bitstreamBufferPtr), au_len);
            send_ms = std::chrono::duration<double, std::milli>(clock::now() - ts0).count();
        }
        pipe.nv.nvEncUnlockBitstream(pipe.enc, pipe.bitstream);
        if (!send_ok) {
            std::fprintf(stderr, "TCP send failed\n");
            break;
        }

        frames++;
        if (is_idr) idrs++;
        win_frames++;
        win_bytes += au_len;

        auto now = clock::now();
        double dt = std::chrono::duration<double>(now - win_t0).count();
        if (dt >= 0.5 || frames == 1) {
            double fps_now = dt > 0.0 ? static_cast<double>(win_frames) / dt : 0.0;
            double mbps = dt > 0.0 ? (static_cast<double>(win_bytes) * 8.0) / (dt * 1e6) : 0.0;
            std::printf("STATS frames=%llu idr=%llu fps=%.1f mbps=%.2f send_ms=%.2f au=%u\n",
                        static_cast<unsigned long long>(frames),
                        static_cast<unsigned long long>(idrs),
                        fps_now, mbps, send_ms, au_len);
            std::fflush(stdout);
            win_t0 = now;
            win_frames = 0;
            win_bytes = 0;
        }
    }

    if (sock != INVALID_SOCKET) {
        closesocket(sock);
        WSACleanup();
    }
    return 0;
}
