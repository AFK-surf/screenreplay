#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <wrl/client.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <climits>
#include <memory>
#include <cstdlib>
#include "rp_buf.h"
#include "wsola.h"
#include "nvenc_win.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")

using Microsoft::WRL::ComPtr;

namespace {

enum Codec { kH264 = 0, kHevc = 1, kAv1 = 2, kGif = 3 };

struct Part {
  std::wstring path;
  LONGLONG offset;  // 100 ns units
  LONGLONG trim;
  LONGLONG end;
};

// at: 100 ns; x..h are scaled by job.scale, rx..rh are in source pixels.
struct Crop {
  LONGLONG at;
  int x, y, w, h;
  int rx, ry, rw, rh;
};

struct Job {
  std::vector<Part> parts;
  std::vector<Crop> crops;
  std::wstring output;
  int width = 0, height = 0, fps = 30, bitrate = 8000000;
  int srcWidth = 0, srcHeight = 0;
  int bt601 = 0, full = 0;
  int codec = kH264;
  int quality = -1;  // -1: hit job.bitrate; 0..2: low, medium, high at constant quality
  double scale = 1.0;
  double speed = 1.0;
  LONGLONG total = 1;
};

std::atomic<int> state{0};  // 0 idle, 1 running, 2 done, -1 failed, -2 cancelled
std::atomic<double> progress{0.0};
std::atomic<bool> cancel{false};
std::atomic<long> failure{0};
std::mutex mu;
std::thread worker;

std::wstring wide(const char *utf8) {
  int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &w[0], n);
  return w;
}

#define CHECK(x)                \
  do {                          \
    HRESULT hr_ = (x);          \
    if (FAILED(hr_)) return hr_; \
  } while (0)

// Constant-quality ladders from PinShot's RTX 5080 calibration (its Balanced / High / Original tiers), by Codec.
const int kNvencCq[3][3] = {{31, 26, 21}, {33, 27, 22}, {41, 34, 28}};
const int kMfQuality[3][3] = {{58, 72, 86}, {54, 70, 86}, {56, 72, 88}};

int tier(const Job &job) { return std::max(0, std::min(2, job.quality)); }

HRESULT video_output_type(const Job &job, IMFMediaType **out) {
  ComPtr<IMFMediaType> t;
  CHECK(MFCreateMediaType(&t));
  CHECK(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
  CHECK(t->SetGUID(MF_MT_SUBTYPE, job.codec == kHevc ? MFVideoFormat_HEVC : job.codec == kAv1 ? MFVideoFormat_AV1 : MFVideoFormat_H264));
  // Microsoft's H.264 encoder needs a bitrate on its output type even when it is run at constant quality.
  CHECK(t->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)job.bitrate));
  CHECK(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
  CHECK(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, job.width, job.height));
  CHECK(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, job.fps, 1));
  CHECK(MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
  // Leave AV1 profile unset; MF encoder defaults to 8-bit Main for BGRA.
  if (job.codec != kAv1)
    CHECK(t->SetUINT32(MF_MT_MPEG2_PROFILE, job.codec == kHevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_High));
  CHECK(t->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, (UINT32)(job.fps * 2)));
  t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
  t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
  t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
  t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
  *out = t.Detach();
  return S_OK;
}

HRESULT video_input_type(const Job &job, IMFMediaType **out) {
  ComPtr<IMFMediaType> t;
  CHECK(MFCreateMediaType(&t));
  CHECK(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
  CHECK(t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32));
  CHECK(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
  CHECK(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, job.width, job.height));
  CHECK(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, job.fps, 1));
  CHECK(MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
  *out = t.Detach();
  return S_OK;
}

HRESULT pcm_type(IMFMediaType **out) {
  ComPtr<IMFMediaType> t;
  CHECK(MFCreateMediaType(&t));
  CHECK(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
  CHECK(t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
  CHECK(t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
  CHECK(t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000));
  CHECK(t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
  CHECK(t->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4));
  CHECK(t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4));
  CHECK(t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
  *out = t.Detach();
  return S_OK;
}

HRESULT aac_type(IMFMediaType **out) {
  ComPtr<IMFMediaType> t;
  CHECK(MFCreateMediaType(&t));
  CHECK(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
  CHECK(t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC));
  CHECK(t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
  CHECK(t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000));
  CHECK(t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
  CHECK(t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 128000 / 8));
  CHECK(t->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0));
  CHECK(t->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29));
  *out = t.Detach();
  return S_OK;
}

// Rate-control fallback ladder (strictest first). A quality job first asks for constant quality: peak-constrained
// VBR starves scrolling frames of short clips. NVIDIA AV1 pads static frames to full bitrate unless MinQP is set, so
// AV1 tries PeakConstrainedVBR + MinQP=14 before falling back.
HRESULT encoding_parameters(const Job &job, int level, IMFAttributes **out) {
  *out = nullptr;
  if (job.quality >= 0) {
    if (level == 0) {
      ComPtr<IMFAttributes> a;
      CHECK(MFCreateAttributes(&a, 4));
      a->SetUINT32(CODECAPI_AVEncMPVGOPSize, (UINT32)(job.fps * 2));
      a->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
      a->SetUINT32(CODECAPI_AVEncCommonQuality, (UINT32)kMfQuality[job.codec][tier(job)]);
      // PinShot's 75 took 2.4x as long on 4K60 recordings (NVIDIA MFT) for 0.3 dB; 50 keeps the old export's pace.
      a->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, 50u);
      *out = a.Detach();
      return S_OK;
    }
    level--;
  }
  // step: 0 peak+MinQP (AV1), 1 peak, 2 avg, 3 encoder default
  const int step = job.codec == kAv1 ? level : level + 1;
  if (step >= 3) return S_OK;
  ComPtr<IMFAttributes> a;
  CHECK(MFCreateAttributes(&a, 8));
  a->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, (UINT32)job.bitrate);
  a->SetUINT32(CODECAPI_AVEncMPVGOPSize, (UINT32)(job.fps * 2));
  if (step <= 1) {
    a->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
    a->SetUINT32(CODECAPI_AVEncCommonMaxBitRate, (UINT32)job.bitrate);
    a->SetUINT32(CODECAPI_AVEncCommonBufferSize, (UINT32)((uint64_t)job.bitrate * 250 / 1000));
    // AV1 hardware MFTs run much slower at high QualityVsSpeed; 25 keeps throughput high while MinQP guards quality.
    a->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, job.codec == kAv1 ? 25u : 70u);
  }
  if (step == 0) a->SetUINT32(CODECAPI_AVEncVideoMinQP, 14);
  *out = a.Detach();
  return S_OK;
}

// The sink writer can take constant quality as an attribute yet leave the encoder on its default rate control;
// read it back through ICodecAPI and fall back to peak-constrained VBR when the encoder refuses it.
void hold_quality(const Job &job, IMFSinkWriter *writer, DWORD stream) {
  ComPtr<ICodecAPI> api;
  if (FAILED(writer->GetServiceForStream(stream, GUID_NULL, IID_PPV_ARGS(&api)))) return;
  auto set = [&](const GUID &key, UINT32 value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    return api->SetValue(&key, &v);
  };
  set(CODECAPI_AVEncCommonQualityVsSpeed, 50u);
  if (SUCCEEDED(set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality)) &&
      SUCCEEDED(set(CODECAPI_AVEncCommonQuality, (UINT32)kMfQuality[job.codec][tier(job)]))) {
    VARIANT got;
    VariantInit(&got);
    if (FAILED(api->GetValue(&CODECAPI_AVEncCommonRateControlMode, &got)) ||
        (got.vt == VT_UI4 && got.ulVal == (ULONG)eAVEncCommonRateControlMode_Quality))
      return;
  }
  set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
  set(CODECAPI_AVEncCommonMeanBitRate, (UINT32)job.bitrate);
  set(CODECAPI_AVEncCommonMaxBitRate, (UINT32)job.bitrate);
  set(CODECAPI_AVEncCommonBufferSize, (UINT32)((uint64_t)job.bitrate * 250 / 1000));
  if (job.codec == kAv1) set(CODECAPI_AVEncVideoMinQP, 14);
}

const Crop &crop_at(const Job &job, LONGLONG t) {
  size_t i = 0;
  for (size_t k = 0; k < job.crops.size(); k++) {
    if (job.crops[k].at <= t) i = k;
  }
  return job.crops[i];
}

// Where crop c of a tw x th NV12 frame lands in the job.width x job.height output (centred, black around it).
// False when nothing of it shows.
bool crop_rects(const Job &job, const Crop &c, UINT32 tw, UINT32 th, RECT &srect, RECT &drect) {
  const int dw = job.width, dh = job.height;
  const int cw = c.w < 2 || c.h < 2 ? 0 : std::min(c.w, dw), ch = cw == 0 ? 0 : std::min(c.h, dh);
  const int ox = (dw - cw) / 2, oy = (dh - ch) / 2;
  int sx = c.rx, sy = c.ry;
  int sw = job.scale < 1.0 ? (int)(cw / job.scale + 0.5) : cw;
  int sh = job.scale < 1.0 ? (int)(ch / job.scale + 0.5) : ch;
  int dx = ox, dy = oy, w = cw, h = ch;
  if (sx < 0) {
    int cut = (int)(-sx * job.scale + 0.5);
    dx += cut;
    w -= cut;
    sw += sx;
    sx = 0;
  }
  if (sy < 0) {
    int cut = (int)(-sy * job.scale + 0.5);
    dy += cut;
    h -= cut;
    sh += sy;
    sy = 0;
  }
  if (sx + sw > (int)tw) {
    int over = sx + sw - (int)tw;
    sw = (int)tw - sx;
    w -= (int)(over * job.scale + 0.5);
  }
  if (sy + sh > (int)th) {
    int over = sy + sh - (int)th;
    sh = (int)th - sy;
    h -= (int)(over * job.scale + 0.5);
  }
  if (w <= 0 || h <= 0 || sw < 2 || sh < 2) return false;
  srect = {sx & ~1, sy & ~1, std::min<LONG>((LONG)tw, (sx + sw + 1) & ~1), std::min<LONG>((LONG)th, (sy + sh + 1) & ~1)};
  if (srect.right <= srect.left) srect.right = std::min<LONG>((LONG)tw, srect.left + 2);
  if (srect.bottom <= srect.top) srect.bottom = std::min<LONG>((LONG)th, srect.top + 2);
  drect = {dx, dy, std::min(dw, dx + w), std::min(dh, dy + h)};
  return true;
}

struct GpuCropper {
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<ID3D11VideoContext> vctx;
  ComPtr<ID3D11Texture2D> nv12;
  UINT32 nv12_w = 0, nv12_h = 0;
  ComPtr<ID3D11VideoProcessorEnumerator> vpe;
  ComPtr<ID3D11VideoProcessor> vp;
  ComPtr<ID3D11VideoProcessorInputView> in_view;
  UINT32 vp_in_w = 0, vp_in_h = 0, vp_out_w = 0, vp_out_h = 0;
  std::vector<ComPtr<ID3D11Texture2D>> pool;
  std::vector<std::pair<ID3D11Texture2D *, ComPtr<ID3D11VideoProcessorOutputView>>> out_views;
  ComPtr<ID3D11Texture2D> staging;
  UINT32 st_w = 0, st_h = 0;

  void init(ID3D11Device *d, ID3D11DeviceContext *c) {
    dev = d;
    ctx = c;
    if (dev) dev.As(&vdev);
    if (ctx) ctx.As(&vctx);
  }

  HRESULT take_dst(int dw, int dh, ComPtr<ID3D11Texture2D> &dst) {
    for (auto &t : pool) {
      t->AddRef();
      if (t->Release() == 1) {
        dst = t;
        return S_OK;
      }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)dw;
    td.Height = (UINT)dh;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    CHECK(dev->CreateTexture2D(&td, nullptr, &dst));
    if (pool.size() < 16) pool.push_back(dst);
    return S_OK;
  }

  HRESULT clear_black(ID3D11Texture2D *dst) {
    ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(dev->CreateRenderTargetView(dst, nullptr, &rtv));
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ctx->ClearRenderTargetView(rtv.Get(), black);
    return S_OK;
  }

  HRESULT crop(const Job &job, IMFSample *source, LONGLONG t, IMFSample **out) {
    *out = nullptr;
    if (!dev || !ctx) return E_FAIL;
    ComPtr<IMFMediaBuffer> in;
    ComPtr<IMFDXGIBuffer> dxgi;
    ComPtr<ID3D11Texture2D> src_tex;
    UINT sub = 0;
    CHECK(source->GetBufferByIndex(0, &in));
    CHECK(in.As(&dxgi));
    CHECK(dxgi->GetResource(IID_PPV_ARGS(&src_tex)));
    CHECK(dxgi->GetSubresourceIndex(&sub));

    D3D11_TEXTURE2D_DESC sdesc{};
    src_tex->GetDesc(&sdesc);
    const int dw = job.width, dh = job.height;
    const Crop &c = crop_at(job, t);
    const int cw = c.w < 2 || c.h < 2 ? 0 : std::min(c.w, dw), ch = cw == 0 ? 0 : std::min(c.h, dh);
    const int ox = (dw - cw) / 2, oy = (dh - ch) / 2;

    ComPtr<ID3D11Texture2D> dst_tex;
    CHECK(take_dst(dw, dh, dst_tex));

    if (sdesc.Format == DXGI_FORMAT_NV12) {
      if (!vdev || !vctx) return E_FAIL;
      UINT32 fw = job.srcWidth > 0 ? std::min<UINT32>((UINT32)job.srcWidth, sdesc.Width) : sdesc.Width;
      UINT32 fh = job.srcHeight > 0 ? std::min<UINT32>((UINT32)job.srcHeight, sdesc.Height) : sdesc.Height;
      UINT32 tw = fw & ~1u, th = fh & ~1u;
      if (tw < 2 || th < 2) return E_FAIL;

      RECT srect, drect;
      if (!crop_rects(job, c, tw, th, srect, drect)) {
        CHECK(clear_black(dst_tex.Get()));
      } else {
        if (!nv12 || nv12_w != tw || nv12_h != th) {
          in_view.Reset();
          nv12.Reset();
          D3D11_TEXTURE2D_DESC td{};
          td.Width = tw;
          td.Height = th;
          td.MipLevels = td.ArraySize = 1;
          td.Format = DXGI_FORMAT_NV12;
          td.SampleDesc.Count = 1;
          td.Usage = D3D11_USAGE_DEFAULT;
          td.BindFlags = D3D11_BIND_DECODER;
          CHECK(dev->CreateTexture2D(&td, nullptr, &nv12));
          nv12_w = tw;
          nv12_h = th;
        }
        D3D11_BOX cbox = {0, 0, 0, tw, th, 1};
        ctx->CopySubresourceRegion(nv12.Get(), 0, 0, 0, 0, src_tex.Get(), sub, &cbox);

        if (!vp || vp_in_w != tw || vp_in_h != th || vp_out_w != (UINT32)dw || vp_out_h != (UINT32)dh) {
          in_view.Reset();
          out_views.clear();
          vp.Reset();
          vpe.Reset();
          D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
          cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
          cd.InputFrameRate = {(UINT)job.fps, 1};
          cd.InputWidth = tw;
          cd.InputHeight = th;
          cd.OutputFrameRate = {(UINT)job.fps, 1};
          cd.OutputWidth = (UINT)dw;
          cd.OutputHeight = (UINT)dh;
          cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
          CHECK(vdev->CreateVideoProcessorEnumerator(&cd, &vpe));
          CHECK(vdev->CreateVideoProcessor(vpe.Get(), 0, &vp));
          vp_in_w = tw;
          vp_in_h = th;
          vp_out_w = (UINT32)dw;
          vp_out_h = (UINT32)dh;
        }
        if (!in_view) {
          D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
          ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
          CHECK(vdev->CreateVideoProcessorInputView(nv12.Get(), vpe.Get(), &ivd, &in_view));
        }
        ComPtr<ID3D11VideoProcessorOutputView> out_view;
        for (auto &e : out_views) {
          if (e.first == dst_tex.Get()) {
            out_view = e.second;
            break;
          }
        }
        if (!out_view) {
          D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
          ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
          CHECK(vdev->CreateVideoProcessorOutputView(dst_tex.Get(), vpe.Get(), &ovd, &out_view));
          // Only cache views for pooled textures; non-pooled textures may be freed and their pointer reused.
          for (auto &t : pool) {
            if (t.Get() == dst_tex.Get()) {
              out_views.emplace_back(dst_tex.Get(), out_view);
              break;
            }
          }
        }

        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.YCbCr_Matrix = job.bt601 ? 0 : 1;
        in_cs.Nominal_Range = job.full ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &in_cs);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.RGB_Range = 0;
        vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &out_cs);

        RECT trect = {0, 0, dw, dh};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srect);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &drect);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &trect);

        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = in_view.Get();
        CHECK(vctx->VideoProcessorBlt(vp.Get(), out_view.Get(), 0, 1, &st));
      }
    } else if (sdesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
      const int src_w = job.srcWidth > 0 ? std::min(job.srcWidth, (int)sdesc.Width) : (int)sdesc.Width;
      const int src_h = job.srcHeight > 0 ? std::min(job.srcHeight, (int)sdesc.Height) : (int)sdesc.Height;
      int sx = c.x, w = cw, dx = ox;
      if (sx < 0) {
        dx -= sx;
        w += sx;
        sx = 0;
      }
      if (sx + w > src_w) w = src_w - sx;
      int sy = c.y, h = ch, dy = oy;
      if (sy < 0) {
        dy -= sy;
        h += sy;
        sy = 0;
      }
      if (sy + h > src_h) h = src_h - sy;
      if (w < dw || h < dh || dx > 0 || dy > 0) CHECK(clear_black(dst_tex.Get()));
      if (w > 0 && h > 0) {
        D3D11_BOX box = {(UINT)sx, (UINT)sy, 0, (UINT)(sx + w), (UINT)(sy + h), 1};
        ctx->CopySubresourceRegion(dst_tex.Get(), 0, (UINT)dx, (UINT)dy, 0, src_tex.Get(), sub, &box);
      }
    } else {
      return E_FAIL;
    }

    ComPtr<IMFMediaBuffer> ob;
    CHECK(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), dst_tex.Get(), 0, FALSE, &ob));
    ComPtr<IMF2DBuffer> ob2d;
    DWORD cb = (DWORD)(dw * dh * 4);
    if (SUCCEEDED(ob.As(&ob2d))) ob2d->GetContiguousLength(&cb);
    ob->SetCurrentLength(cb);
    ComPtr<IMFSample> sample;
    CHECK(MFCreateSample(&sample));
    CHECK(sample->AddBuffer(ob.Get()));
    *out = sample.Detach();
    return S_OK;
  }
};

HRESULT cropped(const Job &job, IMFSample *source, LONGLONG t, IMFSample **out) {
  *out = nullptr;
  ComPtr<IMFMediaBuffer> in;
  CHECK(source->ConvertToContiguousBuffer(&in));
  ComPtr<IMF2DBuffer> in2d;
  BYTE *src = nullptr;
  LONG pitch = 0;
  DWORD srcLen = 0;
  bool locked2d = SUCCEEDED(in.As(&in2d)) && SUCCEEDED(in2d->Lock2D(&src, &pitch));
  if (!locked2d) CHECK(in->Lock(&src, nullptr, &srcLen));
  const Crop &c = crop_at(job, t);
  const int dw = job.width, dh = job.height;
  ComPtr<IMFMediaBuffer> ob;
  HRESULT hr = MFCreateMemoryBuffer((DWORD)(dw * dh * 4), &ob);
  if (SUCCEEDED(hr)) {
    BYTE *dst = nullptr;
    hr = ob->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
      memset(dst, 0, (size_t)dw * dh * 4);
      const int cw = c.w < 2 || c.h < 2 ? 0 : std::min(c.w, dw), ch = cw == 0 ? 0 : std::min(c.h, dh);
      const int ox = (dw - cw) / 2, oy = (dh - ch) / 2;
      if (pitch == 0) pitch = job.srcWidth * 4;
      for (int y = 0; y < ch; y++) {
        const int sy = c.y + y;
        if (sy < 0 || sy >= job.srcHeight) continue;
        int sx = c.x, w = cw, dx = ox;
        if (sx < 0) {
          dx -= sx;
          w += sx;
          sx = 0;
        }
        if (sx + w > job.srcWidth) w = job.srcWidth - sx;
        if (w <= 0) continue;
        memcpy(dst + ((size_t)(oy + y) * dw + dx) * 4, src + (ptrdiff_t)sy * pitch + (size_t)sx * 4, (size_t)w * 4);
      }
      ob->Unlock();
      ob->SetCurrentLength((DWORD)(dw * dh * 4));
    }
  }
  if (locked2d) in2d->Unlock2D();
  else in->Unlock();
  CHECK(hr);
  ComPtr<IMFSample> sample;
  CHECK(MFCreateSample(&sample));
  CHECK(sample->AddBuffer(ob.Get()));
  *out = sample.Detach();
  return S_OK;
}

template <class F>
HRESULT with_pixels(GpuCropper &gpu, IMFSample *sample, int width, F use) {
  ComPtr<IMFMediaBuffer> b;
  if (gpu.dev && gpu.ctx && SUCCEEDED(sample->GetBufferByIndex(0, &b))) {
    ComPtr<IMFDXGIBuffer> dxgi;
    ComPtr<ID3D11Texture2D> src;
    UINT sub = 0;
    if (SUCCEEDED(b.As(&dxgi)) && SUCCEEDED(dxgi->GetResource(IID_PPV_ARGS(&src))) &&
        SUCCEEDED(dxgi->GetSubresourceIndex(&sub))) {
      D3D11_TEXTURE2D_DESC sd{};
      src->GetDesc(&sd);
      if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM && sd.Width > 0 && sd.Height > 0) {
        if (!gpu.staging || gpu.st_w != sd.Width || gpu.st_h != sd.Height) {
          gpu.staging.Reset();
          D3D11_TEXTURE2D_DESC td = sd;
          td.MipLevels = td.ArraySize = 1;
          td.Usage = D3D11_USAGE_STAGING;
          td.BindFlags = 0;
          td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          td.MiscFlags = 0;
          if (SUCCEEDED(gpu.dev->CreateTexture2D(&td, nullptr, &gpu.staging))) {
            gpu.st_w = sd.Width;
            gpu.st_h = sd.Height;
          }
        }
        if (gpu.staging) {
          D3D11_BOX box = {0, 0, 0, sd.Width, sd.Height, 1};
          gpu.ctx->CopySubresourceRegion(gpu.staging.Get(), 0, 0, 0, 0, src.Get(), sub, &box);
          D3D11_MAPPED_SUBRESOURCE mapped{};
          if (SUCCEEDED(gpu.ctx->Map(gpu.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            HRESULT hr = use((const BYTE *)mapped.pData, (LONG)mapped.RowPitch);
            gpu.ctx->Unmap(gpu.staging.Get(), 0);
            return hr;
          }
        }
      }
    }
  }
  b.Reset();
  CHECK(sample->ConvertToContiguousBuffer(&b));
  ComPtr<IMF2DBuffer> b2d;
  BYTE *px = nullptr;
  LONG pitch = 0;
  DWORD len = 0;
  if (SUCCEEDED(b.As(&b2d)) && SUCCEEDED(b2d->Lock2D(&px, &pitch))) {
    HRESULT hr = use(px, pitch);
    b2d->Unlock2D();
    return hr;
  }
  CHECK(b->Lock(&px, nullptr, &len));
  HRESULT hr = use(px, (LONG)width * 4);
  b->Unlock();
  return hr;
}

class Gif {
 public:
  ~Gif() {
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
  }

  // Empty path: dry-run byte counter for GIF size estimation.
  HRESULT open(const std::wstring &path, int w, int h) {
    w_ = w;
    h_ = h;
    if (!path.empty()) {
      file_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    }
    last_.assign((size_t)w * h, 0);
    shown_ = false;
    const uint8_t head[] = {'G', 'I', 'F', '8', '9', 'a', (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)h, (uint8_t)(h >> 8), 0, 0, 0,
                            // NETSCAPE2.0 infinite loop
                            0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0};
    out_.insert(out_.end(), head, head + sizeof head);
    return S_OK;
  }

  HRESULT add(const BYTE *px, LONG pitch, LONGLONG t) {
    const int w = w_, h = h_;
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    cur_.resize((size_t)w * h);
    for (int y = 0; y < h; y++) {
      const BYTE *row = px + (ptrdiff_t)y * pitch;
      uint32_t *c = &cur_[(size_t)y * w];
      const uint32_t *l = &last_[(size_t)y * w];
      for (int x = 0; x < w; x++) {
        c[x] = ((uint32_t)row[x * 4 + 2] << 16) | ((uint32_t)row[x * 4 + 1] << 8) | row[x * 4];
        if (!shown_ || !same(c[x], l[x])) {
          x0 = std::min(x0, x);
          x1 = std::max(x1, x);
          y0 = std::min(y0, y);
          y1 = std::max(y1, y);
        }
      }
    }
    if (x1 < 0) return S_OK;
    CHECK(flush(t));
    pending_at_ = shown_ ? t : 0;
    frame(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    shown_ = true;
    return out_.size() > (1 << 20) ? drain() : S_OK;
  }

  HRESULT finish(LONGLONG end) {
    CHECK(flush(end));
    out_.push_back(0x3B);
    CHECK(drain());
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    file_ = INVALID_HANDLE_VALUE;
    return S_OK;
  }

  uint64_t first_bytes() const { return first_bytes_; }
  uint64_t later_bytes() const { return later_bytes_; }
  uint64_t frames() const { return frames_; }

 private:
  struct Box {
    size_t from, to;
    uint64_t count;
    uint64_t score;
  };
  struct Color {
    uint32_t r, g, b, count;
    uint32_t bin;
  };

  static LONGLONG hundredths(LONGLONG t) { return (t + 50000) / 100000; }

  HRESULT flush(LONGLONG t) {
    if (pending_.empty()) return S_OK;
    const LONGLONG d = std::max<LONGLONG>(1, std::min<LONGLONG>(65535, hundredths(t) - hundredths(pending_at_)));
    const uint8_t gce[] = {0x21, 0xF9, 4, (uint8_t)((1 << 2) | (pending_transparent_ >= 0 ? 1 : 0)), (uint8_t)d, (uint8_t)(d >> 8),
                           (uint8_t)(pending_transparent_ >= 0 ? pending_transparent_ : 0), 0};
    out_.insert(out_.end(), gce, gce + sizeof gce);
    out_.insert(out_.end(), pending_.begin(), pending_.end());
    (frames_ == 0 ? first_bytes_ : later_bytes_) += sizeof gce + pending_.size();
    frames_++;
    pending_.clear();
    return S_OK;
  }

  HRESULT drain() {
    if (file_ == INVALID_HANDLE_VALUE) {
      out_.clear();
      return S_OK;
    }
    size_t at = 0;
    while (at < out_.size()) {
      DWORD put = 0;
      if (!WriteFile(file_, out_.data() + at, (DWORD)std::min<size_t>(out_.size() - at, 1 << 24), &put, nullptr))
        return HRESULT_FROM_WIN32(GetLastError());
      at += put;
    }
    out_.clear();
    return S_OK;
  }

  // +-3/255 tolerance suppresses decode noise on static regions.
  static bool same(uint32_t a, uint32_t b) {
    if (a == b) return true;
    const int dr = (int)((a >> 16) & 0xFF) - (int)((b >> 16) & 0xFF), dg = (int)((a >> 8) & 0xFF) - (int)((b >> 8) & 0xFF),
              db = (int)(a & 0xFF) - (int)(b & 0xFF);
    return dr <= 3 && dr >= -3 && dg <= 3 && dg >= -3 && db <= 3 && db >= -3;
  }

  static uint32_t bin_of(uint32_t c) { return ((c >> 18) & 0x3F) << 12 | ((c >> 10) & 0x3F) << 6 | ((c >> 2) & 0x3F); }

  void frame(int bx, int by, int bw, int bh) {
    const bool first = !shown_;
    if (bins_.empty()) bins_.assign(1 << 18, -1);
    colors_.clear();
    bool unchanged = false;
    for (int y = by; y < by + bh; y++) {
      const uint32_t *c = &cur_[(size_t)y * w_], *l = &last_[(size_t)y * w_];
      for (int x = bx; x < bx + bw; x++) {
        if (!first && same(c[x], l[x])) {
          unchanged = true;
          continue;
        }
        const uint32_t b = bin_of(c[x]);
        int32_t &k = bins_[b];
        if (k < 0) {
          k = (int32_t)colors_.size();
          colors_.push_back({0, 0, 0, 0, b});
        }
        Color &e = colors_[k];
        e.r += (c[x] >> 16) & 0xFF;
        e.g += (c[x] >> 8) & 0xFF;
        e.b += c[x] & 0xFF;
        e.count++;
      }
    }
    const size_t room = unchanged ? 255 : 256;
    std::vector<uint32_t> table;
    std::vector<uint8_t> index_of_color(colors_.size());
    if (colors_.size() <= room) {
      for (size_t i = 0; i < colors_.size(); i++) {
        const Color &e = colors_[i];
        table.push_back(mean(e.r, e.count) << 16 | mean(e.g, e.count) << 8 | mean(e.b, e.count));
        index_of_color[i] = (uint8_t)i;
      }
    } else {
      median_cut(room, table);
      for (size_t i = 0; i < colors_.size(); i++) {
        const Color &e = colors_[i];
        const int r = (int)mean(e.r, e.count), g = (int)mean(e.g, e.count), b = (int)mean(e.b, e.count);
        int best = 0, bestd = INT_MAX;
        for (size_t k = 0; k < table.size(); k++) {
          const int dr = r - (int)(table[k] >> 16), dg = g - (int)((table[k] >> 8) & 0xFF), db = b - (int)(table[k] & 0xFF);
          const int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
          if (d < bestd) {
            bestd = d;
            best = (int)k;
          }
        }
        index_of_color[i] = (uint8_t)best;
      }
    }
    const bool dither = colors_.size() > room;
    const int bw16 = (bw + 15) / 16, bh16 = (bh + 15) / 16;
    if (dither) {
      smooth_.assign((size_t)bw16 * bh16, 0);
      for (int j = 0; j < bh16; j++)
        for (int i = 0; i < bw16; i++) smooth_[(size_t)j * bw16 + i] = gif_smooth(bx + i * 16, by + j * 16, std::min(16, bw - i * 16), std::min(16, bh - j * 16), first) ? 1 : 0;
      if (near_.empty()) near_.assign(1 << 18, -1);
    }
    const int transparent = unchanged ? (int)table.size() : -1;
    int bits = 1;
    while ((1u << bits) < table.size() + (unchanged ? 1 : 0)) bits++;
    indices_.resize((size_t)bw * bh);
    size_t n = 0;
    for (int y = by; y < by + bh; y++) {
      const uint32_t *c = &cur_[(size_t)y * w_];
      uint32_t *l = &last_[(size_t)y * w_];
      for (int x = bx; x < bx + bw; x++) {
        if (!first && same(c[x], l[x])) {
          indices_[n++] = (uint8_t)transparent;
        } else {
          if (dither && smooth_[(size_t)((y - by) / 16) * bw16 + (x - bx) / 16]) {
            indices_[n++] = ordered(c[x], x, y, table);
          } else {
            indices_[n++] = index_of_color[bins_[bin_of(c[x])]];
          }
          l[x] = c[x];
        }
      }
    }
    for (const Color &e : colors_) bins_[e.bin] = -1;
    for (uint32_t b : near_used_) near_[b] = -1;
    near_used_.clear();
    const uint8_t desc[] = {0x2C, (uint8_t)bx, (uint8_t)(bx >> 8), (uint8_t)by, (uint8_t)(by >> 8), (uint8_t)bw, (uint8_t)(bw >> 8),
                            (uint8_t)bh, (uint8_t)(bh >> 8), (uint8_t)(0x80 | (bits - 1))};
    pending_.assign(desc, desc + sizeof desc);
    for (size_t k = 0; k < (1u << bits); k++) {
      const uint32_t c = k < table.size() ? table[k] : 0;
      pending_.push_back((uint8_t)(c >> 16));
      pending_.push_back((uint8_t)(c >> 8));
      pending_.push_back((uint8_t)c);
    }
    pending_transparent_ = transparent;
    lzw(std::max(2, bits));
  }

  static uint32_t mean(uint32_t sum, uint32_t count) { return count ? (sum + count / 2) / count : 0; }

  static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

  uint8_t ordered(uint32_t c, int x, int y, const std::vector<uint32_t> &table) {
    static const int bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    const uint8_t a = nearest(c, table);
    const int v[3] = {(int)((c >> 16) & 0xFF), (int)((c >> 8) & 0xFF), (int)(c & 0xFF)};
    const int p[3] = {(int)(table[a] >> 16), (int)((table[a] >> 8) & 0xFF), (int)(table[a] & 0xFF)};
    const int e[3] = {v[0] - p[0], v[1] - p[1], v[2] - p[2]};
    if (std::abs(e[0]) <= 3 && std::abs(e[1]) <= 3 && std::abs(e[2]) <= 3) return a;
    const uint32_t mirror = (uint32_t)clamp255(v[0] + e[0]) << 16 | (uint32_t)clamp255(v[1] + e[1]) << 8 | (uint32_t)clamp255(v[2] + e[2]);
    const uint8_t b = nearest(mirror, table);
    if (b == a) return a;
    const int q[3] = {(int)(table[b] >> 16), (int)((table[b] >> 8) & 0xFF), (int)(table[b] & 0xFF)};
    const double s[3] = {(double)(q[0] - p[0]), (double)(q[1] - p[1]), (double)(q[2] - p[2])};
    const double len = s[0] * s[0] + s[1] * s[1] + s[2] * s[2];
    const double along = len > 0 ? (e[0] * s[0] + e[1] * s[1] + e[2] * s[2]) / len : 0;
    const double threshold = (bayer[(y & 3) * 4 + (x & 3)] + 0.5) / 16.0;
    return along > threshold ? b : a;
  }

  uint8_t nearest(uint32_t c, const std::vector<uint32_t> &table) {
    const uint32_t b = bin_of(c);
    if (near_[b] >= 0) return (uint8_t)near_[b];
    const int r = (int)((c >> 16) & 0xFF), g = (int)((c >> 8) & 0xFF), bl = (int)(c & 0xFF);
    int best = 0, bestd = INT_MAX;
    for (size_t k = 0; k < table.size(); k++) {
      const int dr = r - (int)(table[k] >> 16), dg = g - (int)((table[k] >> 8) & 0xFF), db = bl - (int)(table[k] & 0xFF);
      const int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
      if (d < bestd) {
        bestd = d;
        best = (int)k;
      }
    }
    near_[b] = best;
    near_used_.push_back(b);
    return (uint8_t)best;
  }

  bool gif_smooth(int x0, int y0, int w, int h, bool first) const {
    int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
    int count = 0;
    uint32_t seen[8];
    int distinct = 0;
    for (int y = y0; y < y0 + h; y++) {
      const uint32_t *c = &cur_[(size_t)y * w_], *l = &last_[(size_t)y * w_];
      for (int x = x0; x < x0 + w; x++) {
        if (!first && same(c[x], l[x])) continue;
        count++;
        const int v[3] = {(int)((c[x] >> 16) & 0xFF), (int)((c[x] >> 8) & 0xFF), (int)(c[x] & 0xFF)};
        for (int k = 0; k < 3; k++) {
          lo[k] = std::min(lo[k], v[k]);
          hi[k] = std::max(hi[k], v[k]);
        }
        const uint32_t nb[2] = {x > x0 ? c[x - 1] : c[x], y > y0 ? c[x - w_] : c[x]};
        for (uint32_t m : nb) {
          const int dr = (int)((m >> 16) & 0xFF) - v[0], dg = (int)((m >> 8) & 0xFF) - v[1], db = (int)(m & 0xFF) - v[2];
          if (dr > 8 || dr < -8 || dg > 8 || dg < -8 || db > 8 || db < -8) return false;
        }
        if (distinct < 8) {
          const uint32_t b = bin_of(c[x]);
          bool have = false;
          for (int i = 0; i < distinct; i++) have = have || seen[i] == b;
          if (!have) seen[distinct++] = b;
        }
      }
    }
    if (count < w * h / 2) return false;
    const int span = std::max(hi[0] - lo[0], std::max(hi[1] - lo[1], hi[2] - lo[2]));
    return span >= 10 && distinct >= 6;
  }

  void median_cut(size_t room, std::vector<uint32_t> &table) {
    std::vector<Box> boxes;
    auto measure = [&](size_t from, size_t to) {
      uint64_t count = 0, sum[3] = {0, 0, 0};
      for (size_t i = from; i < to; i++) {
        const Color &e = colors_[i];
        sum[0] += e.r;
        sum[1] += e.g;
        sum[2] += e.b;
        count += e.count;
      }
      if (to - from < 2 || count == 0) return Box{from, to, count, 0};
      const double m[3] = {(double)sum[0] / count, (double)sum[1] / count, (double)sum[2] / count};
      double error = 0;
      for (size_t i = from; i < to; i++) {
        const Color &e = colors_[i];
        const double d[3] = {(double)e.r / e.count - m[0], (double)e.g / e.count - m[1], (double)e.b / e.count - m[2]};
        error += e.count * (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      }
      return Box{from, to, count, (uint64_t)error};
    };
    boxes.push_back(measure(0, colors_.size()));
    while (boxes.size() < room) {
      size_t pick = 0;
      for (size_t i = 1; i < boxes.size(); i++)
        if (boxes[i].score > boxes[pick].score) pick = i;
      Box b = boxes[pick];
      if (b.score == 0) break;
      uint32_t lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
      for (size_t i = b.from; i < b.to; i++) {
        const Color &e = colors_[i];
        const uint32_t v[3] = {mean(e.r, e.count), mean(e.g, e.count), mean(e.b, e.count)};
        for (int k = 0; k < 3; k++) {
          lo[k] = std::min(lo[k], v[k]);
          hi[k] = std::max(hi[k], v[k]);
        }
      }
      int axis = 0;
      for (int k = 1; k < 3; k++)
        if (hi[k] - lo[k] > hi[axis] - lo[axis]) axis = k;
      std::sort(colors_.begin() + b.from, colors_.begin() + b.to, [axis](const Color &a, const Color &c) {
        const uint32_t va = axis == 0 ? mean(a.r, a.count) : axis == 1 ? mean(a.g, a.count) : mean(a.b, a.count);
        const uint32_t vc = axis == 0 ? mean(c.r, c.count) : axis == 1 ? mean(c.g, c.count) : mean(c.b, c.count);
        return va < vc;
      });
      uint64_t half = 0;
      size_t cut = b.from + 1;
      for (size_t i = b.from; i < b.to - 1; i++) {
        half += colors_[i].count;
        cut = i + 1;
        if (half * 2 >= b.count) break;
      }
      boxes[pick] = measure(b.from, cut);
      boxes.push_back(measure(cut, b.to));
    }
    for (size_t i = 0; i < colors_.size(); i++) bins_[colors_[i].bin] = (int32_t)i;
    for (const Box &b : boxes) {
      uint64_t r = 0, g = 0, bl = 0, n = 0;
      for (size_t i = b.from; i < b.to; i++) {
        r += colors_[i].r;
        g += colors_[i].g;
        bl += colors_[i].b;
        n += colors_[i].count;
      }
      if (n == 0) n = 1;
      table.push_back((uint32_t)((r + n / 2) / n) << 16 | (uint32_t)((g + n / 2) / n) << 8 | (uint32_t)((bl + n / 2) / n));
    }
  }

  void lzw(int min_bits) {
    pending_.push_back((uint8_t)min_bits);
    const int clear = 1 << min_bits, eoi = clear + 1;
    int bits = min_bits + 1, next = eoi + 1, top = (1 << bits) - 1;
    bool cleared = false;
    static const int kSlots = 8192;
    if (keys_.empty()) {
      keys_.assign(kSlots, -1);
      codes_.assign(kSlots, 0);
    }
    std::fill(keys_.begin(), keys_.end(), -1);
    std::vector<uint8_t> data;
    uint32_t acc = 0;
    int held = 0;
    auto put = [&](int code) {
      acc |= (uint32_t)code << held;
      held += bits;
      while (held >= 8) {
        data.push_back((uint8_t)acc);
        acc >>= 8;
        held -= 8;
      }
      if (cleared) {
        bits = min_bits + 1;
        top = (1 << bits) - 1;
        cleared = false;
      } else if (next > top && bits < 12) {
        bits++;
        top = bits == 12 ? 4096 : (1 << bits) - 1;
      }
    };
    put(clear);
    const size_t n = indices_.size();
    int prefix = n ? indices_[0] : 0;
    for (size_t i = 1; i < n; i++) {
      const int c = indices_[i];
      const int key = (prefix << 8) | c;
      int slot = (int)(((uint32_t)key * 2654435761u) >> 19) & (kSlots - 1);
      while (keys_[slot] >= 0 && keys_[slot] != key) slot = (slot + 1) & (kSlots - 1);
      if (keys_[slot] == key) {
        prefix = codes_[slot];
        continue;
      }
      put(prefix);
      if (next < 4096) {
        keys_[slot] = key;
        codes_[slot] = (int16_t)next++;
      } else {
        std::fill(keys_.begin(), keys_.end(), -1);
        next = eoi + 1;
        cleared = true;
        put(clear);
      }
      prefix = c;
    }
    put(prefix);
    put(eoi);
    if (held > 0) data.push_back((uint8_t)acc);
    for (size_t at = 0; at < data.size(); at += 255) {
      const size_t k = std::min<size_t>(255, data.size() - at);
      pending_.push_back((uint8_t)k);
      pending_.insert(pending_.end(), data.begin() + at, data.begin() + at + k);
    }
    pending_.push_back(0);
  }

  HANDLE file_ = INVALID_HANDLE_VALUE;
  int w_ = 0, h_ = 0;
  bool shown_ = false;
  std::vector<uint32_t> last_, cur_;
  std::vector<int32_t> bins_;
  std::vector<uint8_t> smooth_;
  std::vector<int32_t> near_;
  std::vector<uint32_t> near_used_;
  std::vector<Color> colors_;
  std::vector<uint8_t> indices_;
  std::vector<int32_t> keys_;
  std::vector<int16_t> codes_;
  std::vector<uint8_t> out_, pending_;
  LONGLONG pending_at_ = 0;
  int pending_transparent_ = -1;
  uint64_t first_bytes_ = 0, later_bytes_ = 0, frames_ = 0;
};

// Workaround for NVIDIA AV1 MFT writing 1920x1088 max_frame_size in sequence headers regardless of output size:
// patch av01 box dimensions and sequence-header OBUs (av1C + keyframes) in place.
class Av1Sized {
 public:
  Av1Sized(HANDLE f, int w, int h) : f_(f), w_(w), h_(h) {}

  HRESULT run() {
    LARGE_INTEGER size{};
    GetFileSizeEx(f_, &size);
    walk(0, (uint64_t)size.QuadPart);
    return hr_;
  }

 private:
  struct Box {
    char type[5];
    uint64_t start, body, end;
  };

  bool read(uint64_t at, void *to, DWORD n) {
    LARGE_INTEGER p;
    p.QuadPart = (LONGLONG)at;
    DWORD got = 0;
    return SetFilePointerEx(f_, p, nullptr, FILE_BEGIN) && ReadFile(f_, to, n, &got, nullptr) && got == n;
  }

  void write(uint64_t at, const void *from, DWORD n) {
    LARGE_INTEGER p;
    p.QuadPart = (LONGLONG)at;
    DWORD put = 0;
    if (!SetFilePointerEx(f_, p, nullptr, FILE_BEGIN) || !WriteFile(f_, from, n, &put, nullptr) || put != n)
      hr_ = HRESULT_FROM_WIN32(GetLastError());
  }

  static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; }

  std::vector<Box> boxes(uint64_t s, uint64_t e) {
    std::vector<Box> out;
    for (uint64_t at = s; at + 8 <= e;) {
      uint8_t h[16] = {};
      if (!read(at, h, at + 16 <= e ? 16 : 8)) break;
      uint64_t n = be32(h), head = 8;
      if (n == 1) {
        n = (uint64_t)be32(h + 8) << 32 | be32(h + 12);
        head = 16;
      } else if (n == 0) {
        n = e - at;
      }
      if (n < head || at + n > e) break;
      Box b;
      memcpy(b.type, h + 4, 4);
      b.type[4] = 0;
      b.start = at;
      b.body = at + head;
      b.end = at + n;
      out.push_back(b);
      at += n;
    }
    return out;
  }

  const Box *find(const std::vector<Box> &in, const char *type) {
    for (const Box &b : in)
      if (strcmp(b.type, type) == 0) return &b;
    return nullptr;
  }

  void walk(uint64_t s, uint64_t e) {
    const auto top = boxes(s, e);
    const Box *moov = find(top, "moov");
    if (!moov) return;
    for (const Box &trak : boxes(moov->body, moov->end)) {
      if (strcmp(trak.type, "trak") != 0) continue;
      const auto t = boxes(trak.body, trak.end);
      const Box *mdia = find(t, "mdia");
      if (!mdia) continue;
      const auto m = boxes(mdia->body, mdia->end);
      const Box *minf = find(m, "minf");
      if (!minf) continue;
      const auto mi = boxes(minf->body, minf->end);
      const Box *stbl = find(mi, "stbl");
      if (stbl) track(boxes(stbl->body, stbl->end));
    }
  }

  void track(const std::vector<Box> &stbl) {
    const Box *stsd = find(stbl, "stsd");
    if (!stsd) return;
    const auto entries = boxes(stsd->body + 8, stsd->end);
    if (entries.empty() || strcmp(entries[0].type, "av01") != 0) return;
    const Box &av01 = entries[0];
    if (av01.body + 28 > av01.end) return;
    const uint8_t wh[4] = {(uint8_t)(w_ >> 8), (uint8_t)w_, (uint8_t)(h_ >> 8), (uint8_t)h_};
    write(av01.body + 24, wh, 4);
    if (av01.body + 78 <= av01.end) {
      if (const Box *c = find(boxes(av01.body + 78, av01.end), "av1C")) {
        if (c->end >= c->body + 4) in_place(c->body + 4, c->end - c->body - 4);
      }
    }
    const Box *stsz = find(stbl, "stsz"), *stsc = find(stbl, "stsc"), *stss = find(stbl, "stss");
    const Box *stco = find(stbl, "stco"), *co64 = find(stbl, "co64");
    if (!stsz || !stsc || !stss || !(stco || co64)) return;
    std::vector<uint8_t> z(stsz->end - stsz->body), c((stco ? stco : co64)->end - (stco ? stco : co64)->body);
    std::vector<uint8_t> r(stsc->end - stsc->body), k(stss->end - stss->body);
    if (z.size() < 12 || c.size() < 8 || r.size() < 8 || k.size() < 8) return;
    if (!read(stsz->body, z.data(), (DWORD)z.size()) || !read((stco ? stco : co64)->body, c.data(), (DWORD)c.size()) ||
        !read(stsc->body, r.data(), (DWORD)r.size()) || !read(stss->body, k.data(), (DWORD)k.size()))
      return;
    const uint32_t fixed = be32(&z[4]), count = be32(&z[8]);
    if (count > 10000000u) return;
    const uint32_t chunks = be32(&c[4]), runs = be32(&r[4]), keys = be32(&k[4]);
    std::vector<uint64_t> at(count, 0);
    std::vector<uint32_t> size(count, fixed);
    if (!fixed)
      for (uint32_t i = 0; i < count && 12 + 4 * (size_t)i + 4 <= z.size(); i++) size[i] = be32(&z[12 + 4 * i]);
    const size_t chunk_stride = stco ? 4 : 8;
    const uint32_t max_chunks = (uint32_t)std::min<size_t>(chunks, (c.size() - 8) / chunk_stride);
    uint32_t n = 0;
    for (uint32_t i = 0; i < runs && 8 + 12 * (size_t)i + 12 <= r.size(); i++) {
      const uint32_t raw_first = be32(&r[8 + 12 * i]);
      const uint32_t per = be32(&r[12 + 12 * i]);
      if (raw_first == 0 || per == 0) continue;
      const uint32_t first = raw_first - 1;
      const uint32_t last = (i + 1 < runs && 8 + 12 * (size_t)(i + 1) + 4 <= r.size())
                                ? (be32(&r[8 + 12 * (i + 1)]) > 0 ? be32(&r[8 + 12 * (i + 1)]) - 1 : max_chunks)
                                : max_chunks;
      for (uint32_t ch = first; ch < last && ch < max_chunks; ch++) {
        uint64_t place = stco ? be32(&c[8 + 4 * (size_t)ch])
                              : ((uint64_t)be32(&c[8 + 8 * (size_t)ch]) << 32 | be32(&c[12 + 8 * (size_t)ch]));
        for (uint32_t j = 0; j < per && n < count; j++, n++) {
          at[n] = place;
          place += size[n];
        }
      }
    }
    for (uint32_t i = 0; i < keys && 8 + 4 * (size_t)i + 4 <= k.size(); i++) {
      const uint32_t raw_s = be32(&k[8 + 4 * i]);
      if (raw_s == 0) continue;
      const uint32_t s = raw_s - 1;
      if (s < n) in_place(at[s], size[s]);
    }
  }

  void in_place(uint64_t at, uint64_t n) {
    if (n == 0 || n > (64u << 20)) return;
    std::vector<uint8_t> b((size_t)n);
    if (!read(at, b.data(), (DWORD)n)) return;
    bool changed = false;
    for (size_t p = 0; p < b.size();) {
      const uint8_t h = b[p];
      const int type = (h >> 3) & 15, ext = (h >> 2) & 1, has_size = (h >> 1) & 1;
      size_t q = p + 1 + ext, len = 0;
      if (has_size) {
        for (int i = 0; i < 8 && q < b.size(); i++) {
          const uint8_t x = b[q++];
          len |= (size_t)(x & 0x7F) << (7 * i);
          if (!(x & 0x80)) break;
        }
      } else {
        len = b.size() - q;
      }
      if (q + len > b.size()) break;
      if (type == 1) changed |= sequence(b.data() + q, len);
      p = q + len;
    }
    if (changed) write(at, b.data(), (DWORD)n);
  }

  // AV1 5.5.1 sequence header OBU bit-level patch.
  bool sequence(uint8_t *b, size_t n) {
    size_t at = 0;
    auto f = [&](int bits) {
      uint32_t v = 0;
      for (int i = 0; i < bits; i++, at++) v = v << 1 | (at < n * 8 ? (b[at >> 3] >> (7 - (at & 7))) & 1 : 0);
      return v;
    };
    f(3);
    f(1);
    if (f(1)) {
      f(5);
    } else {
      bool model = false;
      int delay_bits = 0;
      if (f(1)) {
        f(32);
        f(32);
        if (f(1)) {
          int zeros = 0;
          while (!f(1) && zeros < 32) zeros++;
          f(zeros);
        }
        model = f(1) != 0;
        if (model) {
          delay_bits = (int)f(5) + 1;
          f(32);
          f(5);
          f(5);
        }
      }
      const bool display = f(1) != 0;
      const int points = (int)f(5) + 1;
      for (int i = 0; i < points; i++) {
        f(12);
        if (f(5) > 7) f(1);
        if (model && f(1)) {
          f(delay_bits);
          f(delay_bits);
          f(1);
        }
        if (display && f(1)) f(4);
      }
    }
    const int wb = (int)f(4) + 1, hb = (int)f(4) + 1;
    if (at + wb + hb > n * 8 || w_ - 1 >= (1 << wb) || h_ - 1 >= (1 << hb)) return false;
    auto put = [&](int bits, uint32_t v) {
      for (int i = bits - 1; i >= 0; i--, at++) {
        const uint8_t m = (uint8_t)(1 << (7 - (at & 7)));
        if ((v >> i) & 1) b[at >> 3] |= m;
        else b[at >> 3] &= (uint8_t)~m;
      }
    };
    put(wb, (uint32_t)w_ - 1);
    put(hb, (uint32_t)h_ - 1);
    return true;
  }

  HANDLE f_;
  int w_, h_;
  HRESULT hr_ = S_OK;
};

HRESULT av1_sized(const std::wstring &path, int width, int height) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
  HRESULT hr = Av1Sized(f, width, height).run();
  CloseHandle(f);
  return hr;
}

// Rename HEVC sample entry 'hev1' to 'hvc1' in place so exported MP4s play in QuickTime, Safari, and iOS.
void hevc_hvc1(const std::wstring &path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  auto be32 = [](const uint8_t *b) -> uint32_t { return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]; };
  auto read_box = [&](uint64_t off, uint64_t limit, uint64_t &body, uint64_t &end, char type[4]) -> bool {
    if (off + 8 > limit) return false;
    LARGE_INTEGER p;
    p.QuadPart = (LONGLONG)off;
    uint8_t h[16] = {};
    DWORD got = 0;
    const DWORD want = (DWORD)std::min<uint64_t>(16, limit - off);
    if (!SetFilePointerEx(f, p, nullptr, FILE_BEGIN) || !ReadFile(f, h, want, &got, nullptr) || got < 8) return false;
    uint64_t n = be32(h), head = 8;
    if (n == 1) {
      if (got < 16) return false;
      n = (uint64_t)be32(h + 8) << 32 | be32(h + 12);
      head = 16;
    } else if (n == 0) {
      n = limit - off;
    }
    if (n < head || off + n > limit) return false;
    memcpy(type, h + 4, 4);
    body = off + head;
    end = off + n;
    return true;
  };
  auto find_child = [&](uint64_t from, uint64_t limit, const char want[4], uint64_t &body, uint64_t &end) -> bool {
    char ty[4];
    for (uint64_t off = from; read_box(off, limit, body, end, ty); off = end) {
      if (memcmp(ty, want, 4) == 0) return true;
    }
    return false;
  };
  LARGE_INTEGER fsz{};
  uint64_t moov_b = 0, moov_e = 0;
  if (GetFileSizeEx(f, &fsz) && fsz.QuadPart >= 16 && find_child(0, (uint64_t)fsz.QuadPart, "moov", moov_b, moov_e)) {
    uint64_t tb = 0, te = 0;
    char ty[4];
    for (uint64_t off = moov_b; read_box(off, moov_e, tb, te, ty); off = te) {
      if (memcmp(ty, "trak", 4) != 0) continue;
      uint64_t mb, me, nb, ne, sb, se, db, de, eb, ee;
      if (!find_child(tb, te, "mdia", mb, me)) continue;
      if (!find_child(mb, me, "minf", nb, ne)) continue;
      if (!find_child(nb, ne, "stbl", sb, se)) continue;
      if (!find_child(sb, se, "stsd", db, de)) continue;
      if (db + 8 >= de) continue;
      if (!read_box(db + 8, de, eb, ee, ty)) continue;
      if (memcmp(ty, "hev1", 4) == 0) {
        LARGE_INTEGER at;
        at.QuadPart = (LONGLONG)(db + 8 + 4);
        DWORD put = 0;
        if (SetFilePointerEx(f, at, nullptr, FILE_BEGIN)) WriteFile(f, "hvc1", 4, &put, nullptr);
      }
    }
  }
  CloseHandle(f);
}

struct ScopedTimerPeriod {
  bool active = false;
  ScopedTimerPeriod() { active = timeBeginPeriod(1) == TIMERR_NOERROR; }
  ~ScopedTimerPeriod() { if (active) timeEndPeriod(1); }
};

// Omit audio stream when no segment has audio; an empty track fails SinkWriter::Finalize (MF_E_SINK_NO_SAMPLES_PROCESSED).
bool any_sound(const Job &job) {
  for (const auto &part : job.parts) {
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(part.path.c_str(), nullptr, &reader))) continue;
    ComPtr<IMFMediaType> native;
    if (SUCCEEDED(reader->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &native))) return true;
  }
  return false;
}

// Picture size (display aperture when coded larger) and colour of a reader's first video stream.
void native_shape(IMFSourceReader *reader, UINT32 &w, UINT32 &h, int &bt601, int &full) {
  w = h = 0;
  bt601 = full = 0;
  ComPtr<IMFMediaType> nat;
  if (FAILED(reader->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nat))) return;
  MFGetAttributeSize(nat.Get(), MF_MT_FRAME_SIZE, &w, &h);
  MFVideoArea area{};
  UINT32 cb = 0;
  if ((SUCCEEDED(nat->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof area, &cb)) ||
       SUCCEEDED(nat->GetBlob(MF_MT_GEOMETRIC_APERTURE, (UINT8 *)&area, sizeof area, &cb))) &&
      cb == sizeof area && area.Area.cx > 0 && area.Area.cy > 0) {
    w = (UINT32)area.Area.cx;
    h = (UINT32)area.Area.cy;
  }
  UINT32 m = 0, r = 0;
  bt601 = SUCCEEDED(nat->GetUINT32(MF_MT_YUV_MATRIX, &m)) && m == MFVideoTransferMatrix_BT601;
  full = SUCCEEDED(nat->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &r)) && r == MFNominalRange_0_255;
}

bool nvenc_allowed() {
  char v[8] = {};
  DWORD n = GetEnvironmentVariableA("SCREENREPLAY_NO_NVENC", v, sizeof v);
  return n == 0 || n >= sizeof v || strcmp(v, "0") == 0;
}

// NVENC takes the decoded NV12 frames as they are, so every part must be BT.709 limited range; gives the first
// part's picture size.
bool nvenc_source(const Job &job, int &w, int &h) {
  w = h = 0;
  for (const auto &part : job.parts) {
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(part.path.c_str(), nullptr, &reader))) return false;
    UINT32 pw = 0, ph = 0;
    int bt601 = 0, full = 0;
    native_shape(reader.Get(), pw, ph, bt601, full);
    if (pw < 16 || ph < 16 || bt601 || full) return false;
    if (w == 0) {
      w = (int)pw;
      h = (int)ph;
    }
  }
  return w > 0;
}

std::wstring partial_of(const Job &job) { return job.output + (job.codec == kGif ? L".partial.gif" : L".partial.mp4"); }

struct ExportDevice {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<IMFDXGIDeviceManager> manager;

  HRESULT make() {
    if (manager) return S_OK;
    D3D_FEATURE_LEVEL level;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                            nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context));
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device.As(&mt))) mt->SetMultithreadProtected(TRUE);
    UINT token = 0;
    CHECK(MFCreateDXGIDeviceManager(&token, &manager));
    HRESULT hr = manager->ResetDevice(device.Get(), token);
    if (FAILED(hr)) manager.Reset();
    return hr;
  }
};

HRESULT run(Job job, const std::atomic<bool> &stop, std::atomic<double> &told, Gif *count = nullptr,
            ExportDevice *shared = nullptr) {
  ExportDevice own_device;
  ExportDevice &made = shared ? *shared : own_device;
  CHECK(made.make());
  ScopedTimerPeriod timer_period;
  ComPtr<ID3D11Device> device = made.device;
  ComPtr<ID3D11DeviceContext> context = made.context;
  ComPtr<IMFDXGIDeviceManager> manager = made.manager;
  GpuCropper gpu_crop;
  gpu_crop.init(device.Get(), context.Get());

  const bool gif = job.codec == kGif;
  const bool sound = !gif && job.speed <= 4.0 && any_sound(job);
  const bool sped = job.speed != 1.0;
  const auto scaled = [&](LONGLONG t) { return sped ? (LONGLONG)((double)t / job.speed) : t; };
  const std::wstring partial = partial_of(job);
  Gif own;
  Gif &animation = count ? *count : own;
  ComPtr<IMFSinkWriter> writer;
  DWORD vout = 0, aout = 0;
  ComPtr<IMFMediaType> ai;
  if (sound) CHECK(pcm_type(&ai));
  NvEncExporter nvenc;
  bool use_nvenc = false;
  int first_w = 0, first_h = 0;
  if (!gif && job.quality >= 0 && nvenc_allowed() && nvenc_source(job, first_w, first_h)) {
    const NvEncCodec nc = job.codec == kHevc ? NvEncCodec::Hevc : job.codec == kAv1 ? NvEncCodec::Av1 : NvEncCodec::H264;
    // Constant quality has no size of its own: on busy 4K game footage H.264 "high" ran to 92 Mbps. Peaks are held to
    // 1.5x the tier's rate (job.bitrate), which quiet screen content never reaches.
    use_nvenc = nvenc.open(device.Get(), context.Get(), partial, nc, first_w, first_h, job.width, job.height, job.fps,
                           kNvencCq[job.codec][tier(job)], sound, !job.crops.empty(),
                           (int)std::min<int64_t>(INT_MAX, (int64_t)job.bitrate * 3 / 2));
  }
  if (gif) {
    if (!count) CHECK(animation.open(partial, job.width, job.height));
  } else if (!use_nvenc) {
    ComPtr<IMFAttributes> wattrs;
    CHECK(MFCreateAttributes(&wattrs, 3));
    wattrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    wattrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, manager.Get());
    CHECK(MFCreateSinkWriterFromURL(partial.c_str(), nullptr, wattrs.Get(), &writer));
    ComPtr<IMFMediaType> vo, vi, ao;
    CHECK(video_output_type(job, &vo));
    CHECK(writer->AddStream(vo.Get(), &vout));
    CHECK(video_input_type(job, &vi));
    if (!job.crops.empty()) vi->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)(job.width * 4));
    HRESULT set = E_FAIL;
    int level = 0;
    for (; level < 5 && FAILED(set); level++) {
      ComPtr<IMFAttributes> p;
      CHECK(encoding_parameters(job, level, &p));
      set = writer->SetInputMediaType(vout, vi.Get(), p.Get());
    }
    CHECK(set);
    if (job.quality >= 0 && level == 1) hold_quality(job, writer.Get(), vout);
    if (sound) {
      CHECK(aac_type(&ao));
      CHECK(writer->AddStream(ao.Get(), &aout));
      CHECK(writer->SetInputMediaType(aout, ai.Get(), nullptr));
    }
    CHECK(writer->BeginWriting());
  }

  LONGLONG done = 0;
  const LONGLONG frame = 10000000LL / job.fps;
  LONGLONG next_video = LLONG_MIN;
  ComPtr<IMFSample> held;
  LONGLONG held_src = 0;
  // t: where the frame lands in the export; src: where it is in the selection (crops follow that).
  auto put = [&](IMFSample *sample, LONGLONG t, LONGLONG src) -> HRESULT {
    if (use_nvenc) {
      ComPtr<IMFMediaBuffer> b;
      ComPtr<IMFDXGIBuffer> dxgi;
      ComPtr<ID3D11Texture2D> tex;
      UINT sub = 0;
      CHECK(sample->GetBufferByIndex(0, &b));
      CHECK(b.As(&dxgi));
      CHECK(dxgi->GetResource(IID_PPV_ARGS(&tex)));
      CHECK(dxgi->GetSubresourceIndex(&sub));
      int place[8] = {0, 0, 2, 2, 0, 0, 0, 0};
      if (!job.crops.empty()) {
        RECT sr, dr;
        if (crop_rects(job, crop_at(job, src), (UINT32)job.srcWidth & ~1u, (UINT32)job.srcHeight & ~1u, sr, dr)) {
          dr = {dr.left & ~1, dr.top & ~1, dr.right & ~1, dr.bottom & ~1};
          int sw = sr.right - sr.left, sh = sr.bottom - sr.top, dw = dr.right - dr.left, dh = dr.bottom - dr.top;
          // Unscaled crops stay pixel for pixel: evening the rects may leave them a pixel or two apart.
          if (job.scale >= 1.0) {
            sw = dw = std::min(sw, dw);
            sh = dh = std::min(sh, dh);
          }
          if (sw >= 2 && sh >= 2 && dw >= 2 && dh >= 2) {
            const int p[8] = {sr.left, sr.top, sw, sh, dr.left, dr.top, dw, dh};
            memcpy(place, p, sizeof p);
          }
        }
      }
      if (!nvenc.write_nv12(context.Get(), tex.Get(), sub, job.srcWidth, job.srcHeight, t, frame,
                            job.crops.empty() ? nullptr : place))
        return E_FAIL;
      next_video = t + frame - frame / 10;
      done = std::max(done, src);
      told.store(std::min(0.99, (double)done / (double)job.total));
      return S_OK;
    }
    ComPtr<IMFSample> f = sample;
    if (!job.crops.empty()) {
      f.Reset();
      if (FAILED(gpu_crop.crop(job, sample, src, &f))) CHECK(cropped(job, sample, src, &f));
    }
    if (gif) {
      CHECK(with_pixels(gpu_crop, f.Get(), job.width, [&](const BYTE *px, LONG pitch) { return animation.add(px, pitch, t); }));
    } else {
      f->SetSampleTime(t);
      f->SetSampleDuration(frame);
      CHECK(writer->WriteSample(vout, f.Get()));
    }
    next_video = t + frame - frame / 10;
    done = std::max(done, src);
    told.store(std::min(0.99, (double)done / (double)job.total));
    return S_OK;
  };
  auto offer = [&](IMFSample *sample, LONGLONG src) -> HRESULT {
    const LONGLONG t = scaled(src);
    if (held && t >= next_video) {
      if (t - next_video >= frame / 2) CHECK(put(held.Get(), next_video, held_src));
      held.Reset();
    }
    if (t >= next_video) return put(sample, t, src);
    held = sample;
    held_src = src;
    return S_OK;
  };
  auto write_audio = [&](IMFSample *s) -> HRESULT {
    if (use_nvenc) return nvenc.write_audio_sample(s) ? S_OK : E_FAIL;
    return writer->WriteSample(aout, s);
  };
  std::unique_ptr<Wsola> stretch;
  if (sound && sped) stretch.reset(new Wsola(job.speed));
  LONGLONG fed_to = 0;    // where in the selection the audio fed to the stretcher reaches
  LONGLONG audio_out = 0; // frames of stretched audio written
  std::vector<int16_t> stretched;
  auto write_stretched = [&]() -> HRESULT {
    if (stretched.empty()) return S_OK;
    const DWORD bytes = (DWORD)(stretched.size() * sizeof(int16_t));
    ComPtr<IMFMediaBuffer> buf;
    CHECK(MFCreateMemoryBuffer(bytes, &buf));
    BYTE *p = nullptr;
    CHECK(buf->Lock(&p, nullptr, nullptr));
    memcpy(p, stretched.data(), bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);
    ComPtr<IMFSample> s;
    CHECK(MFCreateSample(&s));
    s->AddBuffer(buf.Get());
    const LONGLONG frames = (LONGLONG)(stretched.size() / 2);
    s->SetSampleTime(audio_out * 10000000LL / 48000);
    s->SetSampleDuration(frames * 10000000LL / 48000);
    audio_out += frames;
    stretched.clear();
    return write_audio(s.Get());
  };
  auto stretch_audio = [&](IMFSample *sample, LONGLONG src) -> HRESULT {
    ComPtr<IMFMediaBuffer> buf;
    CHECK(sample->ConvertToContiguousBuffer(&buf));
    BYTE *p = nullptr;
    DWORD len = 0;
    CHECK(buf->Lock(&p, nullptr, &len));
    const int16_t *pcm = (const int16_t *)p;
    LONGLONG frames = len / 4;
    if (src > fed_to + 10000) stretch->feed(nullptr, (long)((src - fed_to) * 48000 / 10000000LL), false, stretched);
    const LONGLONG skip = src < fed_to ? std::min(frames, (fed_to - src) * 48000 / 10000000LL) : 0;
    stretch->feed(pcm + skip * 2, (long)(frames - skip), false, stretched);
    buf->Unlock();
    fed_to = std::max(fed_to, src + frames * 10000000LL / 48000);
    return write_stretched();
  };
  for (const auto &part : job.parts) {
    ComPtr<IMFAttributes> rattrs;
    CHECK(MFCreateAttributes(&rattrs, 3));
    rattrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager.Get());
    rattrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    rattrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    ComPtr<IMFSourceReader> reader;
    CHECK(MFCreateSourceReaderFromURL(part.path.c_str(), rattrs.Get(), &reader));
    if (use_nvenc) {
      UINT32 w = 0, h = 0;
      native_shape(reader.Get(), w, h, job.bt601, job.full);
      ComPtr<IMFMediaType> want;
      CHECK(MFCreateMediaType(&want));
      want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
      CHECK(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()));
      if (w == 0 || h == 0) {
        ComPtr<IMFMediaType> got;
        if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)))
          MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w, &h);
      }
      job.srcWidth = (int)w & ~1;
      job.srcHeight = (int)h & ~1;
    } else if (job.crops.empty()) {
      ComPtr<IMFMediaType> want;
      CHECK(MFCreateMediaType(&want));
      want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
      MFSetAttributeSize(want.Get(), MF_MT_FRAME_SIZE, job.width, job.height);
      CHECK(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()));
    } else {
      UINT32 w = 0, h = 0;
      native_shape(reader.Get(), w, h, job.bt601, job.full);
      ComPtr<IMFMediaType> want;
      CHECK(MFCreateMediaType(&want));
      want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
      if (SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()))) {
        if (w == 0 || h == 0) {
          ComPtr<IMFMediaType> got;
          if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)))
            MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w, &h);
        }
        job.srcWidth = (int)w;
        job.srcHeight = (int)h;
      } else {
        want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
        CHECK(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()));
        ComPtr<IMFMediaType> got;
        CHECK(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got));
        MFGetAttributeSize(got.Get(), MF_MT_FRAME_SIZE, &w, &h);
        if (job.scale < 1.0) {
          w = (UINT32)(w * job.scale + 0.5) & ~1u;
          h = (UINT32)(h * job.scale + 0.5) & ~1u;
          MFSetAttributeSize(want.Get(), MF_MT_FRAME_SIZE, w, h);
          CHECK(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()));
        }
        job.srcWidth = (int)w;
        job.srcHeight = (int)h;
      }
    }
    bool audio = sound && SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, ai.Get()));
    if (!audio) reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
    if (part.trim > 0) {
      PROPVARIANT at;
      PropVariantInit(&at);
      at.vt = VT_I8;
      at.hVal.QuadPart = part.trim;
      reader->SetCurrentPosition(GUID_NULL, at);
    }
    bool video_done = false, audio_done = !audio;
    ComPtr<IMFSample> before;
    while (!(video_done && audio_done)) {
      if (stop.load()) return E_ABORT;
      DWORD stream = 0, flags = 0;
      LONGLONG ts = 0;
      ComPtr<IMFSample> sample;
      CHECK(reader->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &stream, &flags, &ts, &sample));
      ComPtr<IMFMediaType> current;
      reader->GetCurrentMediaType(stream, &current);
      GUID major = GUID_NULL;
      if (current) current->GetGUID(MF_MT_MAJOR_TYPE, &major);
      const bool is_video = major == MFMediaType_Video;
      if (is_video && before && ((flags & MF_SOURCE_READERF_ENDOFSTREAM) || (sample && ts > part.end))) {
        CHECK(offer(before.Get(), part.offset));
        before.Reset();
      }
      if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        if (is_video) video_done = true;
        else audio_done = true;
        continue;
      }
      if (!sample) continue;
      if (ts > part.end) {
        if (is_video) video_done = true;
        else audio_done = true;
        reader->SetStreamSelection(stream, FALSE);
        continue;
      }
      if (ts < part.trim) {
        if (is_video) before = sample;
        continue;
      }
      if (is_video && before) {
        CHECK(offer(before.Get(), part.offset));
        before.Reset();
      }
      const LONGLONG out = part.offset + (ts - part.trim);
      if (is_video) {
        CHECK(offer(sample.Get(), out));
      } else if (stretch) {
        CHECK(stretch_audio(sample.Get(), out));
      } else {
        sample->SetSampleTime(out);
        CHECK(write_audio(sample.Get()));
      }
    }
    if (held) {
      if (scaled(part.offset + (part.end - part.trim)) - next_video >= frame / 2) CHECK(put(held.Get(), next_video, held_src));
      held.Reset();
    }
  }
  if (gif) {
    CHECK(animation.finish(scaled(job.total)));
    if (count) return S_OK;
  } else {
    if (stretch) {
      stretch->feed(nullptr, 0, true, stretched);
      const LONGLONG most = scaled(job.total) * 48000 / 10000000LL - audio_out;
      if ((LONGLONG)stretched.size() / 2 > most) stretched.resize((size_t)std::max<LONGLONG>(0, most) * 2);
      CHECK(write_stretched());
    }
    if (use_nvenc) {
      if (nvenc.finish(false) == 0) return E_FAIL;
      if (job.codec == kHevc) hevc_hvc1(partial);
    } else {
      CHECK(writer->Finalize());
      writer.Reset();
      if (job.codec == kAv1) CHECK(av1_sized(partial, job.width, job.height));
      else if (job.codec == kHevc) hevc_hvc1(partial);
    }
  }
  if (!MoveFileExW(partial.c_str(), job.output.c_str(), MOVEFILE_WRITE_THROUGH)) return HRESULT_FROM_WIN32(GetLastError());
  return S_OK;
}

bool make_job(const char *plan, const char *crops, int width, int height, int fps, int bitrate, int codec, double scale, double speed,
              int quality, Job &job) {
  job.width = width & ~1;
  job.height = height & ~1;
  job.fps = fps > 0 ? fps : 30;
  job.bitrate = bitrate > 0 ? bitrate : 8000000;
  // Reserve 2% headroom for audio/container overhead under AV1 bitrate control.
  if (codec == kAv1) job.bitrate = (int)((int64_t)job.bitrate * 98 / 100);
  job.codec = codec >= kH264 && codec <= kGif ? codec : kH264;
  job.quality = job.codec != kGif && quality >= 0 ? std::min(quality, 2) : -1;
  job.scale = scale > 0.0 && scale < 1.0 ? scale : 1.0;
  job.speed = speed >= 0.25 && speed <= 32.0 ? speed : 1.0;
  for (const char *c = crops; *c;) {
    const char *nl = strchr(c, '\n');
    std::string line = nl ? std::string(c, nl - c) : std::string(c);
    c = nl ? nl + 1 : c + strlen(c);
    double at = 0, x = 0, y = 0, w = 0, h = 0;
    if (sscanf_s(line.c_str(), "%lf\t%lf\t%lf\t%lf\t%lf", &at, &x, &y, &w, &h) == 5 && w >= 0 && h >= 0)
      job.crops.push_back({(LONGLONG)(at * 10000.0), (int)(x * job.scale + 0.5), (int)(y * job.scale + 0.5), (int)(w * job.scale + 0.5),
                           (int)(h * job.scale + 0.5), (int)(x + 0.5), (int)(y + 0.5), (int)(w + 0.5), (int)(h + 0.5)});
  }
  const char *p = plan;
  LONGLONG last = 0;
  while (*p) {
    const char *nl = strchr(p, '\n');
    std::string line = nl ? std::string(p, nl - p) : std::string(p);
    p = nl ? nl + 1 : p + strlen(p);
    char path[2048];
    double off = 0, trim = 0, end = 0;
    if (sscanf_s(line.c_str(), "%2047[^\t]\t%lf\t%lf\t%lf", path, (unsigned)sizeof path, &off, &trim, &end) != 4) continue;
    Part part{wide(path), (LONGLONG)(off * 10000.0), (LONGLONG)(trim * 10000.0), (LONGLONG)(end * 10000.0)};
    job.parts.push_back(part);
    last = std::max(last, part.offset + part.end);
  }
  if (job.parts.empty() || job.width < 2 || job.height < 2) return false;
  const LONGLONG first_trim = job.parts[0].trim;
  for (auto &part : job.parts) part.offset -= (part.offset == 0 ? 0 : first_trim);
  job.parts[0].offset = 0;
  last = 0;
  for (const auto &part : job.parts) last = std::max(last, part.offset + (part.end - part.trim));
  job.total = std::max<LONGLONG>(1, last);
  return true;
}

Job stretch_of(const Job &job, LONGLONG from, LONGLONG span) {
  Job s = job;
  s.parts.clear();
  for (const Part &p : job.parts) {
    const LONGLONG a = std::max(from, p.offset), b = std::min(from + span, p.offset + (p.end - p.trim));
    if (b <= a) continue;
    s.parts.push_back({p.path, a - from, p.trim + (a - p.offset), p.trim + (b - p.offset)});
  }
  s.crops.clear();
  for (const Crop &c : job.crops)
    s.crops.push_back({std::max<LONGLONG>(0, c.at - from), c.x, c.y, c.w, c.h, c.rx, c.ry, c.rw, c.rh});
  std::stable_sort(s.crops.begin(), s.crops.end(), [](const Crop &x, const Crop &y) { return x.at < y.at; });
  s.total = span;
  return s;
}

HRESULT estimate(const Job &job, const std::atomic<bool> &stop, double *bytes) {
  const LONGLONG second = 10000000LL;
  const int n = (int)std::max<LONGLONG>(1, std::min<LONGLONG>(8, job.total / second));
  uint64_t first = 0, later = 0;
  LONGLONG measured = 0;
  std::atomic<double> unused{0.0};
  ExportDevice shared;
  for (int i = 0; i < n; i++) {
    if (stop.load()) return E_ABORT;
    const LONGLONG span = std::min(second, job.total);
    const LONGLONG from = n == 1 ? 0 : (job.total - span) * i / (n - 1);
    Job s = stretch_of(job, from, span);
    if (s.parts.empty()) continue;
    Gif count;
    CHECK(count.open(L"", s.width, s.height));
    CHECK(run(s, stop, unused, &count, &shared));
    if (i == 0) first = count.first_bytes();
    later += count.later_bytes();
    measured += span - std::min(span, 10000000LL / job.fps);
  }
  const double rate = measured > 0 ? (double)later / (double)measured : 0.0;
  *bytes = 64.0 + (double)first + rate * (double)std::max<LONGLONG>(0, job.total - 10000000LL / job.fps);
  return S_OK;
}

std::thread estimator;
std::atomic<bool> estimate_stop{false};
std::atomic<double> estimated{-2.0};
std::mutex estimate_mu;
std::condition_variable estimate_wake;
Job estimate_job;
uint64_t estimate_gen = 0;    // guarded by estimate_mu
uint64_t estimate_taken = 0;  // guarded by estimate_mu
bool estimate_quit = false;

void estimate_loop() {
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
  for (;;) {
    Job job;
    uint64_t gen = 0;
    {
      std::unique_lock<std::mutex> lock(estimate_mu);
      estimate_wake.wait(lock, [] { return estimate_quit || estimate_taken != estimate_gen; });
      if (estimate_quit) break;
      job = estimate_job;
      gen = estimate_gen;
      estimate_taken = gen;
      estimate_stop.store(false);
    }
    double bytes = 0;
    HRESULT hr = SUCCEEDED(mf) ? estimate(job, estimate_stop, &bytes) : mf;
    std::lock_guard<std::mutex> lock(estimate_mu);
    if (gen == estimate_gen && !estimate_stop.load()) estimated.store(SUCCEEDED(hr) ? bytes : -2.0);
  }
  if (SUCCEEDED(mf)) MFShutdown();
  if (SUCCEEDED(co)) CoUninitialize();
}

}

static void rp_export_at_exit(void);

static void exit_registered() {
  static bool registered = false;
  if (!registered) {
    registered = true;
    atexit(rp_export_at_exit);
  }
}

// plan: "path\toffsetMs\ttrimStartMs\tendMs" lines; crops: "ms\tx\ty\tw\th" lines; codec: 0 H264, 1 HEVC, 2 AV1, 3 GIF.
// quality: -1 encodes to bitrate; 0 low, 1 medium, 2 high at constant quality (NVENC when there is one).
// Returns 0 started, -1 already running, -2 empty job.
extern "C" int32_t rp_export_start(const uint8_t *plan, int64_t plan_len, const uint8_t *output, int64_t output_len,
                                   int32_t width, int32_t height, int32_t fps, int32_t bitrate, int32_t codec,
                                   const uint8_t *crops, int64_t crops_len, double scale, double speed,
                                   int32_t quality) {
  std::lock_guard<std::mutex> lock(mu);
  if (state.load() == 1) return -1;
  if (worker.joinable()) worker.join();
  std::string plan_s = rp_str(plan, plan_len);
  std::string out_s = rp_str(output, output_len);
  std::string crops_s = rp_str(crops, crops_len);
  Job job;
  job.output = wide(out_s.c_str());
  if (!make_job(plan_s.c_str(), crops_s.c_str(), width, height, fps, bitrate, codec, scale, speed, quality, job)) return -2;
  cancel.store(false);
  progress.store(0.0);
  failure.store(0);
  state.store(1);
  exit_registered();
  try {
    worker = std::thread([job]() {
      HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
      HRESULT hr = SUCCEEDED(mf) ? run(job, cancel, progress) : mf;
      if (SUCCEEDED(mf)) MFShutdown();
      if (SUCCEEDED(co)) CoUninitialize();
      const std::wstring partial = partial_of(job);
      if (hr == E_ABORT) {
        DeleteFileW(partial.c_str());
        state.store(-2);
      } else if (FAILED(hr)) {
        failure.store((long)hr);
        DeleteFileW(partial.c_str());
        state.store(-1);
      } else {
        progress.store(1.0);
        state.store(2);
      }
    });
  } catch (...) {
    state.store(0);
    return -1;
  }
  return 0;
}

extern "C" void rp_gif_estimate_start(const uint8_t *plan, int64_t plan_len, int32_t width, int32_t height, int32_t fps,
                                      const uint8_t *crops, int64_t crops_len, double scale, double speed) {
  std::string plan_s = rp_str(plan, plan_len);
  std::string crops_s = rp_str(crops, crops_len);
  Job job;
  const bool made = make_job(plan_s.c_str(), crops_s.c_str(), width, height, fps, 0, kGif, scale, speed, -1, job);
  std::lock_guard<std::mutex> lock(estimate_mu);
  estimate_stop.store(true);
  estimate_gen++;
  if (!made) {
    estimate_taken = estimate_gen;
    estimated.store(-2.0);
    return;
  }
  estimate_job = job;
  estimated.store(-1.0);
  if (!estimator.joinable()) {
    exit_registered();
    try {
      estimator = std::thread(estimate_loop);
    } catch (...) {
      estimated.store(-2.0);
      return;
    }
  }
  estimate_wake.notify_one();
}

// Estimated bytes, -1 while running, -2 unavailable.
extern "C" double rp_gif_estimate(void) { return estimated.load(); }

static void rp_export_at_exit(void) {
  cancel.store(true);
  {
    std::lock_guard<std::mutex> lock(estimate_mu);
    estimate_quit = true;
    estimate_stop.store(true);
  }
  estimate_wake.notify_one();
  if (worker.joinable()) worker.join();
  if (estimator.joinable()) estimator.join();
}

extern "C" int32_t rp_export_state(void) { return state.load(); }

extern "C" double rp_export_progress(void) { return progress.load(); }

extern "C" int32_t rp_export_failure(void) { return (int32_t)failure.load(); }

extern "C" void rp_export_cancel(void) { cancel.store(true); }

extern "C" void rp_export_reset(void) {
  if (state.load() != 1) state.store(0);
}

extern "C" int32_t rp_av1_here(void) {
  static int here = -1;
  if (here >= 0) return here;
  here = 0;
  HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
    MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, MFVideoFormat_AV1};
    IMFActivate **found = nullptr;
    UINT32 n = 0;
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out, &found, &n))) {
      here = n > 0;
      for (UINT32 i = 0; i < n; i++) found[i]->Release();
      CoTaskMemFree(found);
    }
    MFShutdown();
  }
  if (SUCCEEDED(ci)) CoUninitialize();
  return here;
}
