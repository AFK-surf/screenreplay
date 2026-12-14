#include "nvenc_win.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl.h>
#include <string.h>
#include <algorithm>
#include <deque>
#include <vector>

#include "nvEncodeAPI.h"

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

static const GUID kMfAv1Subtype = {
    0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

typedef NVENCSTATUS(NVENCAPI *PFN_NvEncodeAPIGetMaxSupportedVersion)(uint32_t *version);
typedef NVENCSTATUS(NVENCAPI *PFN_NvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST *functionList);

static uint64_t nv_file_size(const std::wstring &path) {
  WIN32_FILE_ATTRIBUTE_DATA fad = {};
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
  }
  return 0;
}

static bool build_av1c_record(const uint8_t *seq_obus, size_t seq_len, std::vector<uint8_t> &out) {
  out.clear();
  if (!seq_obus || seq_len < 4) return false;
  size_t p = 0;
  const uint8_t *sh_payload = NULL;
  size_t sh_len = 0;
  const uint8_t *sh_obu = NULL;
  size_t sh_obu_len = 0;
  while (p < seq_len) {
    uint8_t hdr = seq_obus[p];
    int obu_type = (hdr >> 3) & 15;
    int ext = (hdr >> 2) & 1;
    int has_size = (hdr >> 1) & 1;
    size_t q = p + 1 + (size_t)ext;
    size_t len = 0;
    if (has_size) {
      for (int i = 0; q < seq_len && i < 8; i++) {
        uint8_t x = seq_obus[q++];
        len |= (size_t)(x & 0x7Fu) << (7 * i);
        if (!(x & 0x80u)) break;
      }
    } else {
      len = q < seq_len ? (seq_len - q) : 0;
    }
    if (q + len > seq_len) break;
    if (obu_type == 1) {
      sh_payload = seq_obus + q;
      sh_len = len;
      sh_obu = seq_obus + p;
      sh_obu_len = (q + len) - p;
      break;
    }
    p = q + len;
  }
  if (!sh_payload || sh_len < 4) return false;

  size_t at = 0;
  auto f = [&](int bits) -> uint32_t {
    uint32_t v = 0;
    for (int i = 0; i < bits; i++, at++) {
      v = (v << 1) | (at < sh_len * 8 ? ((sh_payload[at >> 3] >> (7 - (at & 7))) & 1u) : 0u);
    }
    return v;
  };
  uint32_t seq_profile = f(3);
  f(1);
  uint32_t reduced_still = f(1);
  uint32_t seq_level_idx_0 = 0;
  uint32_t seq_tier_0 = 0;
  if (reduced_still) {
    seq_level_idx_0 = f(5);
  } else {
    bool decoder_model = false;
    int delay_bits = 0;
    if (f(1)) {
      f(32);
      f(32);
      if (f(1)) {
        int zeros = 0;
        while (!f(1) && zeros < 32) zeros++;
        f(zeros);
      }
      decoder_model = f(1) != 0;
      if (decoder_model) {
        delay_bits = (int)f(5) + 1;
        f(32);
        f(5);
        f(5);
      }
    }
    bool display_model = f(1) != 0;
    int op_cnt = (int)f(5) + 1;
    for (int i = 0; i < op_cnt; i++) {
      f(12);
      uint32_t lv = f(5);
      uint32_t tr = lv > 7 ? f(1) : 0;
      if (i == 0) {
        seq_level_idx_0 = lv;
        seq_tier_0 = tr;
      }
      if (decoder_model && f(1)) {
        f(delay_bits);
        f(delay_bits);
        f(1);
      }
      if (display_model && f(1)) f(4);
    }
  }
  int wb = (int)f(4) + 1;
  int hb = (int)f(4) + 1;
  f(wb);
  f(hb);
  if (!reduced_still && f(1)) {
    f(4);
    f(3);
  }
  f(1);
  f(1);
  f(1);
  if (!reduced_still) {
    f(1);
    f(1);
    f(1);
    f(1);
    uint32_t e_order = f(1);
    if (e_order) {
      f(1);
      f(1);
    }
    uint32_t force_sc = f(1) ? 2 : f(1);
    if (force_sc > 0 && !f(1)) f(1);
    if (e_order) f(3);
  }
  f(1);
  f(1);
  f(1);
  uint32_t high_bitdepth = f(1);
  uint32_t twelve_bit = (seq_profile == 2 && high_bitdepth) ? f(1) : 0;
  uint32_t mono_chrome = (seq_profile == 1) ? 0 : f(1);
  uint32_t color_desc = f(1);
  uint32_t cp = 2, tc = 2, mc = 2;
  if (color_desc) {
    cp = f(8);
    tc = f(8);
    mc = f(8);
  }
  uint32_t sub_x = 1, sub_y = 1, csp = 0;
  if (mono_chrome) {
    f(1);
    sub_x = 1;
    sub_y = 1;
    csp = 0;
  } else if (cp == 1 && tc == 13 && mc == 0) {
    sub_x = 0;
    sub_y = 0;
    csp = 0;
  } else {
    f(1);
    if (seq_profile == 0) {
      sub_x = 1;
      sub_y = 1;
    } else if (seq_profile == 1) {
      sub_x = 0;
      sub_y = 0;
    } else if (twelve_bit) {
      sub_x = f(1);
      sub_y = sub_x ? f(1) : 0;
    } else {
      sub_x = 1;
      sub_y = 0;
    }
    if (sub_x && sub_y) csp = f(2);
  }

  out.resize(4 + sh_obu_len);
  out[0] = 0x81;
  out[1] = (uint8_t)(((seq_profile & 7u) << 5) | (seq_level_idx_0 & 31u));
  out[2] = (uint8_t)(((seq_tier_0 & 1u) << 7) | ((high_bitdepth & 1u) << 6) | ((twelve_bit & 1u) << 5) |
                     ((mono_chrome & 1u) << 4) | ((sub_x & 1u) << 3) | ((sub_y & 1u) << 2) | (csp & 3u));
  out[3] = 0x00;
  memcpy(out.data() + 4, sh_obu, sh_obu_len);
  return true;
}

static const char kNv12ScaleHlsl[] =
    "Texture2D<unorm float> src_y : register(t0);\n"
    "Texture2D<unorm float2> src_uv : register(t1);\n"
    "RWTexture2D<unorm float> dst_y : register(u0);\n"
    "RWTexture2D<unorm float2> dst_uv : register(u1);\n"
    "cbuffer P : register(b0) { uint in_w, in_h, out_w, out_h; int sx, sy, sw, sh; int dx, dy, dw, dh; };\n"
    "float mitchell(float x) {\n"
    "  x = abs(x);\n"
    "  if (x < 1.0) return ((7.0 * x - 12.0) * x * x + 5.3333333) / 6.0;\n"
    "  if (x < 2.0) return (((-2.3333333 * x + 12.0) * x - 20.0) * x + 10.6666667) / 6.0;\n"
    "  return 0.0;\n"
    "}\n"
    "float sample_y(uint ox, uint oy) {\n"
    "  int u = int(ox) - dx, v = int(oy) - dy;\n"
    "  if (u < 0 || v < 0 || u >= dw || v >= dh) return 16.0 / 255.0;\n"
    "  int x_lo = max(sx, 0), x_hi = min(sx + sw, int(in_w)) - 1;\n"
    "  int y_lo = max(sy, 0), y_hi = min(sy + sh, int(in_h)) - 1;\n"
    "  if (sw == dw && sh == dh) return src_y.Load(int3(clamp(sx + u, x_lo, x_hi), clamp(sy + v, y_lo, y_hi), 0));\n"
    "  float kx = float(sw) / float(dw), ky = float(sh) / float(dh);\n"
    "  float fx = max(1.0, kx), fy = max(1.0, ky);\n"
    "  int rx = min(6, int(ceil(2.0 * fx)));\n"
    "  int ry = min(6, int(ceil(2.0 * fy)));\n"
    "  float cx = float(sx) + (float(u) + 0.5) * kx - 0.5;\n"
    "  float cy = float(sy) + (float(v) + 0.5) * ky - 0.5;\n"
    "  int x0 = int(floor(cx));\n"
    "  int y0 = int(floor(cy));\n"
    "  float acc = 0.0, wsum = 0.0;\n"
    "  for (int j = -ry + 1; j <= ry; j++) {\n"
    "    int yy = clamp(y0 + j, y_lo, y_hi);\n"
    "    float wy = mitchell((float(y0 + j) - cy) / fy);\n"
    "    if (wy == 0.0) continue;\n"
    "    for (int i = -rx + 1; i <= rx; i++) {\n"
    "      int xx = clamp(x0 + i, x_lo, x_hi);\n"
    "      float w = wy * mitchell((float(x0 + i) - cx) / fx);\n"
    "      acc += src_y.Load(int3(xx, yy, 0)) * w;\n"
    "      wsum += w;\n"
    "    }\n"
    "  }\n"
    "  float r = wsum > 0.0 ? acc / wsum : 0.0;\n"
    "  return clamp(round(r * 255.0), 16.0, 235.0) / 255.0;\n"
    "}\n"
    "float2 sample_uv(uint ox, uint oy) {\n"
    "  int cdx = dx / 2, cdy = dy / 2, cdw = dw / 2, cdh = dh / 2;\n"
    "  int csx = sx / 2, csy = sy / 2, csw = sw / 2, csh = sh / 2;\n"
    "  int u = int(ox) - cdx, v = int(oy) - cdy;\n"
    "  if (u < 0 || v < 0 || u >= cdw || v >= cdh) return float2(128.0 / 255.0, 128.0 / 255.0);\n"
    "  int x_lo = max(csx, 0), x_hi = min(csx + csw, int(in_w / 2)) - 1;\n"
    "  int y_lo = max(csy, 0), y_hi = min(csy + csh, int(in_h / 2)) - 1;\n"
    "  if (csw == cdw && csh == cdh) return src_uv.Load(int3(clamp(csx + u, x_lo, x_hi), clamp(csy + v, y_lo, y_hi), 0));\n"
    "  float kx = float(csw) / float(cdw), ky = float(csh) / float(cdh);\n"
    "  float fx = max(1.0, kx), fy = max(1.0, ky);\n"
    "  int rx = min(6, int(ceil(2.0 * fx)));\n"
    "  int ry = min(6, int(ceil(2.0 * fy)));\n"
    "  float cx = float(csx) + (float(u) + 0.5) * kx - 0.5;\n"
    "  float cy = float(csy) + (float(v) + 0.5) * ky - 0.5;\n"
    "  int x0 = int(floor(cx));\n"
    "  int y0 = int(floor(cy));\n"
    "  float2 acc = 0.0;\n"
    "  float wsum = 0.0;\n"
    "  for (int j = -ry + 1; j <= ry; j++) {\n"
    "    int yy = clamp(y0 + j, y_lo, y_hi);\n"
    "    float wy = mitchell((float(y0 + j) - cy) / fy);\n"
    "    if (wy == 0.0) continue;\n"
    "    for (int i = -rx + 1; i <= rx; i++) {\n"
    "      int xx = clamp(x0 + i, x_lo, x_hi);\n"
    "      float w = wy * mitchell((float(x0 + i) - cx) / fx);\n"
    "      acc += src_uv.Load(int3(xx, yy, 0)) * w;\n"
    "      wsum += w;\n"
    "    }\n"
    "  }\n"
    "  float2 r = wsum > 0.0 ? acc / wsum : float2(0.5, 0.5);\n"
    "  return clamp(round(r * 255.0), 16.0, 240.0) / 255.0;\n"
    "}\n"
    "[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  uint ox = id.x * 2;\n"
    "  uint oy = id.y * 2;\n"
    "  if (ox >= out_w || oy >= out_h) return;\n"
    "  dst_y[uint2(ox, oy)] = sample_y(ox, oy);\n"
    "  if (ox + 1 < out_w) dst_y[uint2(ox + 1, oy)] = sample_y(ox + 1, oy);\n"
    "  if (oy + 1 < out_h) dst_y[uint2(ox, oy + 1)] = sample_y(ox, oy + 1);\n"
    "  if (ox + 1 < out_w && oy + 1 < out_h) dst_y[uint2(ox + 1, oy + 1)] = sample_y(ox + 1, oy + 1);\n"
    "  dst_uv[uint2(id.x, id.y)] = sample_uv(id.x, id.y);\n"
    "}\n";

struct NvEncExporter::Impl {
  HMODULE dll = NULL;
  NV_ENCODE_API_FUNCTION_LIST fn = {};
  void *enc = NULL;
  std::wstring out_path;
  std::string codec = "AV1 (NVENC)";
  NvEncCodec kind = NvEncCodec::Av1;
  int out_w = 0, out_h = 0, fps = 60;
  bool need_scale = false;
  bool cropping = false;
  bool use_cs = false;
  bool audio_ok = false;
  bool use_dts = false;
  LONGLONG pts_offset = 0;
  LONGLONG last_dts = 0;
  bool has_last_dts = false;
  // Input times in input (display) order. ScreenReplay hands frames only when the picture changed, so times are
  // sparse: a packet's DTS is the input time `reorder` frames back, not a fixed shift of its own PTS.
  std::deque<LONGLONG> input_pts;
  int reorder = 0;
  LONGLONG frame_dur = 0;
  int64_t emitted = 0;
  bool discard = false;
  HANDLE eos_evt = NULL;

  struct Slot {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11UnorderedAccessView> uav_y;
    ComPtr<ID3D11UnorderedAccessView> uav_uv;
    ComPtr<ID3D11VideoProcessorOutputView> ov;
    NV_ENC_REGISTERED_PTR reg = NULL;
    NV_ENC_INPUT_PTR mapped = NULL;
    NV_ENC_OUTPUT_PTR bs = NULL;
    HANDLE evt = NULL;
    bool in_flight = false;
  };
  std::vector<Slot> pool;
  std::deque<int> inflight;
  int next_slot = 0;

  ComPtr<ID3D11Device> dev_ref;
  ComPtr<ID3D11ComputeShader> cs;
  ComPtr<ID3D11Buffer> cs_cb;
  ComPtr<ID3D11Texture2D> src_copy;
  ComPtr<ID3D11ShaderResourceView> src_srv_y;
  ComPtr<ID3D11ShaderResourceView> src_srv_uv;
  UINT src_copy_w = 0, src_copy_h = 0;

  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<ID3D11VideoContext> vctx;
  ComPtr<ID3D11VideoProcessorEnumerator> vpenum;
  ComPtr<ID3D11VideoProcessor> vp;
  ComPtr<ID3D11VideoProcessorInputView> vp_in_view;
  int vp_in_w = 0, vp_in_h = 0;

  ComPtr<IMFSinkWriter> writer;
  DWORD video_stream = 0;
  DWORD audio_stream = 0;

  ~Impl() {
    if (enc || writer) finish(true);
  }

  void cleanup_nvenc() {
    if (enc) {
      if (eos_evt) {
        NV_ENC_EVENT_PARAMS ep = {};
        ep.version = NV_ENC_EVENT_PARAMS_VER;
        ep.completionEvent = eos_evt;
        fn.nvEncUnregisterAsyncEvent(enc, &ep);
        CloseHandle(eos_evt);
        eos_evt = NULL;
      }
      for (auto &s : pool) {
        if (s.evt) {
          NV_ENC_EVENT_PARAMS ep = {};
          ep.version = NV_ENC_EVENT_PARAMS_VER;
          ep.completionEvent = s.evt;
          fn.nvEncUnregisterAsyncEvent(enc, &ep);
          CloseHandle(s.evt);
          s.evt = NULL;
        }
        if (s.mapped) {
          fn.nvEncUnmapInputResource(enc, s.mapped);
          s.mapped = NULL;
        }
        if (s.bs) {
          fn.nvEncDestroyBitstreamBuffer(enc, s.bs);
          s.bs = NULL;
        }
        if (s.reg) {
          fn.nvEncUnregisterResource(enc, s.reg);
          s.reg = NULL;
        }
      }
      fn.nvEncDestroyEncoder(enc);
      enc = NULL;
    }
    inflight.clear();
    input_pts.clear();
    emitted = 0;
    has_last_dts = false;
    last_dts = 0;
    pool.clear();
    vp_in_view.Reset();
    vp.Reset();
    vpenum.Reset();
    vctx.Reset();
    vdev.Reset();
    src_srv_uv.Reset();
    src_srv_y.Reset();
    src_copy.Reset();
    cs_cb.Reset();
    cs.Reset();
    dev_ref.Reset();
    if (dll) {
      FreeLibrary(dll);
      dll = NULL;
    }
  }

  bool emit_slot(int idx) {
    Slot &s = pool[(size_t)idx];
    NV_ENC_LOCK_BITSTREAM lb = {};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = s.bs;
    bool ok = false;
    if (fn.nvEncLockBitstream(enc, &lb) == NV_ENC_SUCCESS) {
      if (discard) {
        ok = true;
      } else if (lb.bitstreamSizeInBytes > 0 && lb.bitstreamBufferPtr) {
        ComPtr<IMFMediaBuffer> buf;
        BYTE *dst = NULL;
        if (SUCCEEDED(MFCreateMemoryBuffer(lb.bitstreamSizeInBytes, &buf)) &&
            SUCCEEDED(buf->Lock(&dst, NULL, NULL))) {
          memcpy(dst, lb.bitstreamBufferPtr, lb.bitstreamSizeInBytes);
          buf->Unlock();
          buf->SetCurrentLength(lb.bitstreamSizeInBytes);
          ComPtr<IMFSample> sample;
          if (SUCCEEDED(MFCreateSample(&sample))) {
            sample->AddBuffer(buf.Get());
            LONGLONG out_pts = (LONGLONG)lb.outputTimeStamp + pts_offset;
            if (use_dts) {
              LONGLONG dts;
              if (emitted < reorder || input_pts.empty()) {
                dts = (input_pts.empty() ? (LONGLONG)lb.outputTimeStamp : input_pts.front()) - (reorder - emitted) * frame_dur;
              } else {
                dts = input_pts.front();
                input_pts.pop_front();
              }
              emitted++;
              dts += pts_offset;
              if (dts > out_pts) dts = out_pts;
              if (has_last_dts && dts <= last_dts) dts = last_dts + 1;
              if (out_pts < dts) out_pts = dts;
              last_dts = dts;
              has_last_dts = true;
              sample->SetUINT64(MFSampleExtension_DecodeTimestamp, (UINT64)dts);
            }
            sample->SetSampleTime(out_pts);
            sample->SetSampleDuration((LONGLONG)lb.outputDuration);
            if (lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I) {
              sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
            }
            ok = SUCCEEDED(writer->WriteSample(video_stream, sample.Get()));
          }
        }
      } else {
        ok = true;
      }
      fn.nvEncUnlockBitstream(enc, s.bs);
    }
    if (s.mapped) {
      fn.nvEncUnmapInputResource(enc, s.mapped);
      s.mapped = NULL;
    }
    s.in_flight = false;
    return ok;
  }

  bool drain_ready(bool wait_one) {
    while (!inflight.empty()) {
      int idx = inflight.front();
      Slot &s = pool[(size_t)idx];
      if (s.evt) {
        DWORD wr = WaitForSingleObject(s.evt, wait_one ? 20000 : 0);
        if (wr == WAIT_TIMEOUT) return !wait_one;
        if (wr != WAIT_OBJECT_0) return false;
      }
      inflight.pop_front();
      if (!emit_slot(idx)) return false;
      if (wait_one) return true;
    }
    return true;
  }

  bool init_cs(ID3D11Device *dev) {
    ComPtr<ID3DBlob> code, errs;
    if (FAILED(D3DCompile(kNv12ScaleHlsl, sizeof kNv12ScaleHlsl - 1, "nv12_scale", NULL, NULL, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs))) {
      return false;
    }
    if (FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &cs))) return false;
    D3D11_BUFFER_DESC cbd = {48, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    return SUCCEEDED(dev->CreateBuffer(&cbd, NULL, &cs_cb));
  }

  bool init_vp(ID3D11Device *dev, ID3D11DeviceContext *ctx, int in_w, int in_h) {
    if (vp && vp_in_w == in_w && vp_in_h == in_h) return true;
    vp_in_view.Reset();
    for (auto &s : pool) s.ov.Reset();
    vp.Reset();
    vpenum.Reset();
    if (!vdev && FAILED(dev->QueryInterface(IID_PPV_ARGS(&vdev)))) return false;
    if (!vctx && FAILED(ctx->QueryInterface(IID_PPV_ARGS(&vctx)))) return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC d = {};
    d.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    d.InputFrameRate = {(UINT)fps, 1};
    d.InputWidth = (UINT)in_w;
    d.InputHeight = (UINT)in_h;
    d.OutputFrameRate = {(UINT)fps, 1};
    d.OutputWidth = (UINT)out_w;
    d.OutputHeight = (UINT)out_h;
    d.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&d, &vpenum)) ||
        FAILED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp))) {
      return false;
    }
    ComPtr<ID3D11VideoContext1> vctx1;
    if (SUCCEEDED(vctx.As(&vctx1))) {
      vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
      vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    }
    for (auto &s : pool) {
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
      ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      if (FAILED(vdev->CreateVideoProcessorOutputView(s.tex.Get(), vpenum.Get(), &ovd, &s.ov))) return false;
    }
    vp_in_w = in_w;
    vp_in_h = in_h;
    return true;
  }

  bool open(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::wstring &path,
            NvEncCodec ckind, int src_w, int src_h, int w, int h, int target_fps, int cq, bool want_audio,
            bool crop, int max_bps) {
    if (!dev || !ctx || w < 16 || h < 16) return false;
    kind = ckind;
    codec = (kind == NvEncCodec::Hevc) ? "HEVC (NVENC)" : (kind == NvEncCodec::H264 ? "H.264 (NVENC)" : "AV1 (NVENC)");
    const GUID encode_guid = (kind == NvEncCodec::Hevc) ? NV_ENC_CODEC_HEVC_GUID
                             : (kind == NvEncCodec::H264 ? NV_ENC_CODEC_H264_GUID : NV_ENC_CODEC_AV1_GUID);
    const GUID profile_guid = (kind == NvEncCodec::Hevc) ? NV_ENC_HEVC_PROFILE_MAIN_GUID
                              : (kind == NvEncCodec::H264 ? NV_ENC_H264_PROFILE_HIGH_GUID : NV_ENC_AV1_PROFILE_MAIN_GUID);
    out_path = path;
    out_w = w;
    out_h = h;
    fps = target_fps > 0 ? target_fps : 60;
    need_scale = (w != src_w || h != src_h);
    cropping = crop;
    dev_ref = dev;

    dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!dll) {
      cleanup_nvenc();
      return false;
    }
    auto get_max_ver = (PFN_NvEncodeAPIGetMaxSupportedVersion)GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion");
    auto create_inst = (PFN_NvEncodeAPICreateInstance)GetProcAddress(dll, "NvEncodeAPICreateInstance");
    if (!get_max_ver || !create_inst) {
      cleanup_nvenc();
      return false;
    }
    uint32_t max_ver = 0;
    if (get_max_ver(&max_ver) != NV_ENC_SUCCESS) {
      cleanup_nvenc();
      return false;
    }
    uint32_t maj = max_ver >> 4, min = max_ver & 0xF;
    if (maj < NVENCAPI_MAJOR_VERSION || (maj == NVENCAPI_MAJOR_VERSION && min < NVENCAPI_MINOR_VERSION)) {
      cleanup_nvenc();
      return false;
    }

    fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create_inst(&fn) != NV_ENC_SUCCESS) {
      cleanup_nvenc();
      return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp = {};
    sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sp.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sp.device = dev;
    sp.apiVersion = NVENCAPI_VERSION;
    if (fn.nvEncOpenEncodeSessionEx(&sp, &enc) != NV_ENC_SUCCESS || !enc) {
      cleanup_nvenc();
      return false;
    }

    uint32_t ng = 0;
    if (fn.nvEncGetEncodeGUIDCount(enc, &ng) != NV_ENC_SUCCESS || ng == 0) {
      cleanup_nvenc();
      return false;
    }
    std::vector<GUID> guids(ng);
    if (fn.nvEncGetEncodeGUIDs(enc, guids.data(), ng, &ng) != NV_ENC_SUCCESS) {
      cleanup_nvenc();
      return false;
    }
    bool has_codec = false;
    for (uint32_t i = 0; i < ng; i++) {
      if (memcmp(&guids[i], &encode_guid, sizeof(GUID)) == 0) {
        has_codec = true;
        break;
      }
    }
    if (!has_codec) {
      cleanup_nvenc();
      return false;
    }

    auto cap = [&](NV_ENC_CAPS c) -> int {
      NV_ENC_CAPS_PARAM cp = {};
      cp.version = NV_ENC_CAPS_PARAM_VER;
      cp.capsToQuery = c;
      int v = 0;
      return fn.nvEncGetEncodeCaps(enc, encode_guid, &cp, &v) == NV_ENC_SUCCESS ? v : 0;
    };
    int cap_bf = cap(NV_ENC_CAPS_NUM_MAX_BFRAMES);
    int cap_bref = cap(NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE);
    int cap_la = cap(NV_ENC_CAPS_SUPPORT_LOOKAHEAD);
    int cap_taq = cap(NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ);
    int cap_async = cap(NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
    if (!cap_async) {
      cleanup_nvenc();
      return false;
    }

    // Keep SDR output 8-bit NV12: Windows 11 HDR displays/players misroute 10-bit P010 SDR through HDR tone-mapping.
    use_cs = false;
    if ((need_scale || cropping) && init_cs(dev)) {
      D3D11_TEXTURE2D_DESC probe = {};
      probe.Width = (UINT)w;
      probe.Height = (UINT)h;
      probe.MipLevels = 1;
      probe.ArraySize = 1;
      probe.Format = DXGI_FORMAT_NV12;
      probe.SampleDesc.Count = 1;
      probe.Usage = D3D11_USAGE_DEFAULT;
      probe.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
      ComPtr<ID3D11Texture2D> pt;
      ComPtr<ID3D11UnorderedAccessView> py, puv;
      D3D11_UNORDERED_ACCESS_VIEW_DESC uy = {}, uuv = {};
      uy.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      uy.Format = DXGI_FORMAT_R8_UNORM;
      uuv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      uuv.Format = DXGI_FORMAT_R8G8_UNORM;
      if (SUCCEEDED(dev->CreateTexture2D(&probe, NULL, &pt)) &&
          SUCCEEDED(dev->CreateUnorderedAccessView(pt.Get(), &uy, &py)) &&
          SUCCEEDED(dev->CreateUnorderedAccessView(pt.Get(), &uuv, &puv))) {
        use_cs = true;
      } else {
        cs.Reset();
        cs_cb.Reset();
      }
    }
    if (cropping && !use_cs) {
      cleanup_nvenc();
      return false;
    }

    NV_ENC_PRESET_CONFIG pcfg = {};
    pcfg.version = NV_ENC_PRESET_CONFIG_VER;
    pcfg.presetCfg.version = NV_ENC_CONFIG_VER;
    if (fn.nvEncGetEncodePresetConfigEx(enc, encode_guid, NV_ENC_PRESET_P5_GUID,
                                        NV_ENC_TUNING_INFO_HIGH_QUALITY, &pcfg) != NV_ENC_SUCCESS) {
      cleanup_nvenc();
      return false;
    }

    NV_ENC_CONFIG cfg = pcfg.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    cfg.profileGUID = profile_guid;
    uint32_t gop = (uint32_t)(fps * 5);
    cfg.gopLength = gop;
    int bf = std::min(4, cap_bf);
    bool bref_mid = (bf >= 2 && cap_bref != 0);
    cfg.frameIntervalP = (uint32_t)(bf + 1);
    use_dts = (kind != NvEncCodec::Av1 && bf > 0);
    reorder = use_dts ? (bref_mid ? 2 : 1) : 0;
    frame_dur = (10000000LL + fps - 1) / fps;
    pts_offset = (LONGLONG)reorder * frame_dur;

    cfg.rcParams.version = NV_ENC_RC_PARAMS_VER;
    cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
    cfg.rcParams.averageBitRate = 0;
    cfg.rcParams.maxBitRate = max_bps > 0 ? (uint32_t)max_bps : 0;
    cfg.rcParams.vbvBufferSize = max_bps > 0 ? (uint32_t)max_bps : 0;
    cfg.rcParams.vbvInitialDelay = 0;
    cfg.rcParams.targetQuality = (uint8_t)std::max(1, std::min(51, cq));
    cfg.rcParams.targetQualityLSB = 0;
    // P5 + quarter-resolution two-pass: on 4K60 recordings P7 full-resolution took 1.7x real time, 3x this, for
    // 0.1-0.2 dB and under 9% size (RTX 5080); this keeps pace with the old MF export.
    cfg.rcParams.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
    cfg.rcParams.enableAQ = 1;
    cfg.rcParams.aqStrength = 8;
    if (cap_taq) cfg.rcParams.enableTemporalAQ = 1;
    int la_depth = 0;
    if (cap_la) {
      int mpix = (w * h + 500000) / 1000000;
      la_depth = mpix > 5 ? 16 : (mpix > 3 ? 24 : 32);
      cfg.rcParams.enableLookahead = 1;
      cfg.rcParams.lookaheadDepth = (uint16_t)la_depth;
    }

    if (kind == NvEncCodec::Av1) {
      auto &a1 = cfg.encodeCodecConfig.av1Config;
      a1.idrPeriod = gop;
      a1.chromaFormatIDC = 1;
      a1.repeatSeqHdr = 1;
      a1.outputAnnexBFormat = 0;
      a1.inputBitDepth = NV_ENC_BIT_DEPTH_8;
      a1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      a1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
      a1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
      a1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
      a1.colorRange = 0;
      a1.chromaSamplePosition = 1;
      if (bref_mid) a1.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_MIDDLE;
    } else if (kind == NvEncCodec::Hevc) {
      auto &h5 = cfg.encodeCodecConfig.hevcConfig;
      h5.idrPeriod = gop;
      h5.repeatSPSPPS = 1;
      h5.chromaFormatIDC = 1;
      h5.level = NV_ENC_LEVEL_AUTOSELECT;
      h5.tier = NV_ENC_TIER_HEVC_MAIN;
      h5.inputBitDepth = NV_ENC_BIT_DEPTH_8;
      h5.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      auto &vui = h5.hevcVUIParameters;
      vui.videoSignalTypePresentFlag = 1;
      vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
      vui.videoFullRangeFlag = 0;
      vui.colourDescriptionPresentFlag = 1;
      vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
      vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
      vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
      vui.chromaSampleLocationFlag = 1;
      vui.chromaSampleLocationTop = 0;
      vui.chromaSampleLocationBot = 0;
      if (bref_mid) h5.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_MIDDLE;
    } else {
      auto &h4 = cfg.encodeCodecConfig.h264Config;
      h4.idrPeriod = gop;
      h4.repeatSPSPPS = 1;
      h4.chromaFormatIDC = 1;
      h4.level = NV_ENC_LEVEL_AUTOSELECT;
      h4.entropyCodingMode = NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
      h4.adaptiveTransformMode = NV_ENC_H264_ADAPTIVE_TRANSFORM_AUTOSELECT;
      h4.bdirectMode = NV_ENC_H264_BDIRECT_MODE_AUTOSELECT;
      h4.inputBitDepth = NV_ENC_BIT_DEPTH_8;
      h4.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      auto &vui = h4.h264VUIParameters;
      vui.videoSignalTypePresentFlag = 1;
      vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
      vui.videoFullRangeFlag = 0;
      vui.colourDescriptionPresentFlag = 1;
      vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
      vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
      vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
      vui.chromaSampleLocationFlag = 1;
      vui.chromaSampleLocationTop = 0;
      vui.chromaSampleLocationBot = 0;
      if (bref_mid) h4.useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_MIDDLE;
    }

    NV_ENC_INITIALIZE_PARAMS ip = {};
    ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
    ip.encodeGUID = encode_guid;
    ip.presetGUID = NV_ENC_PRESET_P5_GUID;
    ip.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
    ip.encodeWidth = (uint32_t)w;
    ip.encodeHeight = (uint32_t)h;
    ip.darWidth = (uint32_t)w;
    ip.darHeight = (uint32_t)h;
    ip.frameRateNum = (uint32_t)fps;
    ip.frameRateDen = 1;
    ip.enablePTD = 1;
    ip.enableEncodeAsync = 1;
    ip.encodeConfig = &cfg;
    ip.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;

    if (fn.nvEncInitializeEncoder(enc, &ip) != NV_ENC_SUCCESS) {
      cleanup_nvenc();
      return false;
    }

    uint8_t seq_buf[NV_MAX_SEQ_HDR_LEN] = {};
    uint32_t seq_sz = 0;
    NV_ENC_SEQUENCE_PARAM_PAYLOAD spp = {};
    spp.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
    spp.inBufferSize = sizeof seq_buf;
    spp.spsppsBuffer = seq_buf;
    spp.outSPSPPSPayloadSize = &seq_sz;
    std::vector<uint8_t> av1c;
    if (fn.nvEncGetSequenceParams(enc, &spp) != NV_ENC_SUCCESS || seq_sz == 0) {
      cleanup_nvenc();
      return false;
    }
    if (kind == NvEncCodec::Av1 && !build_av1c_record(seq_buf, seq_sz, av1c)) {
      cleanup_nvenc();
      return false;
    }

    eos_evt = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!eos_evt) {
      cleanup_nvenc();
      return false;
    }
    NV_ENC_EVENT_PARAMS eep = {};
    eep.version = NV_ENC_EVENT_PARAMS_VER;
    eep.completionEvent = eos_evt;
    if (fn.nvEncRegisterAsyncEvent(enc, &eep) != NV_ENC_SUCCESS) {
      CloseHandle(eos_evt);
      eos_evt = NULL;
      cleanup_nvenc();
      return false;
    }

    int pool_n = la_depth + bf + 8;
    pool.resize((size_t)pool_n);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = (use_cs ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET) | D3D11_BIND_SHADER_RESOURCE;

    for (int i = 0; i < pool_n; i++) {
      if (FAILED(dev->CreateTexture2D(&td, NULL, &pool[i].tex))) {
        cleanup_nvenc();
        return false;
      }
      if (use_cs) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uy = {}, uuv = {};
        uy.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        uy.Format = DXGI_FORMAT_R8_UNORM;
        uuv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        uuv.Format = DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(dev->CreateUnorderedAccessView(pool[i].tex.Get(), &uy, &pool[i].uav_y)) ||
            FAILED(dev->CreateUnorderedAccessView(pool[i].tex.Get(), &uuv, &pool[i].uav_uv))) {
          cleanup_nvenc();
          return false;
        }
      }
      NV_ENC_REGISTER_RESOURCE rr = {};
      rr.version = NV_ENC_REGISTER_RESOURCE_VER;
      rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
      rr.width = (uint32_t)w;
      rr.height = (uint32_t)h;
      rr.resourceToRegister = pool[i].tex.Get();
      rr.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
      rr.bufferUsage = NV_ENC_INPUT_IMAGE;
      if (fn.nvEncRegisterResource(enc, &rr) != NV_ENC_SUCCESS) {
        cleanup_nvenc();
        return false;
      }
      pool[i].reg = rr.registeredResource;

      NV_ENC_CREATE_BITSTREAM_BUFFER bb = {};
      bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
      if (fn.nvEncCreateBitstreamBuffer(enc, &bb) != NV_ENC_SUCCESS) {
        cleanup_nvenc();
        return false;
      }
      pool[i].bs = bb.bitstreamBuffer;

      pool[i].evt = CreateEventW(NULL, FALSE, FALSE, NULL);
      if (!pool[i].evt) {
        cleanup_nvenc();
        return false;
      }
      NV_ENC_EVENT_PARAMS ep = {};
      ep.version = NV_ENC_EVENT_PARAMS_VER;
      ep.completionEvent = pool[i].evt;
      if (fn.nvEncRegisterAsyncEvent(enc, &ep) != NV_ENC_SUCCESS) {
        CloseHandle(pool[i].evt);
        pool[i].evt = NULL;
        cleanup_nvenc();
        return false;
      }
    }

    if (need_scale && !use_cs) {
      if (!init_vp(dev, ctx, src_w, src_h)) {
        cleanup_nvenc();
        return false;
      }
    }

    ComPtr<IMFAttributes> wattr;
    if (FAILED(MFCreateAttributes(&wattr, 1))) {
      cleanup_nvenc();
      return false;
    }
    wattr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (FAILED(MFCreateSinkWriterFromURL(out_path.c_str(), NULL, wattr.Get(), &writer))) {
      cleanup_nvenc();
      return false;
    }

    ComPtr<IMFMediaType> vid_mt;
    if (FAILED(MFCreateMediaType(&vid_mt))) {
      writer.Reset();
      DeleteFileW(out_path.c_str());
      cleanup_nvenc();
      return false;
    }
    vid_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vid_mt->SetGUID(MF_MT_SUBTYPE, kind == NvEncCodec::Hevc ? MFVideoFormat_HEVC
                                   : (kind == NvEncCodec::H264 ? MFVideoFormat_H264 : kMfAv1Subtype));
    vid_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(vid_mt.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
    MFSetAttributeRatio(vid_mt.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
    MFSetAttributeRatio(vid_mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    vid_mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    vid_mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    vid_mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    vid_mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (kind == NvEncCodec::Av1) {
      vid_mt->SetBlob(MF_MT_USER_DATA, av1c.data(), (UINT32)av1c.size());
    } else {
      vid_mt->SetUINT32(MF_MT_MPEG2_PROFILE,
                        kind == NvEncCodec::Hevc ? eAVEncH265VProfile_Main_420_8 : eAVEncH264VProfile_High);
      vid_mt->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seq_buf, seq_sz);
    }
    if (FAILED(writer->AddStream(vid_mt.Get(), &video_stream)) ||
        FAILED(writer->SetInputMediaType(video_stream, vid_mt.Get(), NULL))) {
      writer.Reset();
      DeleteFileW(out_path.c_str());
      cleanup_nvenc();
      return false;
    }

    if (want_audio) {
      ComPtr<IMFMediaType> a_out, a_in;
      if (SUCCEEDED(MFCreateMediaType(&a_out)) && SUCCEEDED(MFCreateMediaType(&a_in))) {
        a_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        a_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        a_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        a_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        a_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        a_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
        a_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        a_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        a_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        a_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        a_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        a_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        a_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        a_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        if (SUCCEEDED(writer->AddStream(a_out.Get(), &audio_stream)) &&
            SUCCEEDED(writer->SetInputMediaType(audio_stream, a_in.Get(), NULL))) {
          audio_ok = true;
        }
      }
    }

    if (want_audio && !audio_ok) {
      writer.Reset();
      DeleteFileW(out_path.c_str());
      cleanup_nvenc();
      return false;
    }
    if (FAILED(writer->BeginWriting())) {
      writer.Reset();
      DeleteFileW(out_path.c_str());
      cleanup_nvenc();
      return false;
    }
    return true;
  }

  bool ensure_src_copy(UINT w, UINT h, bool for_cs) {
    if (src_copy && src_copy_w == w && src_copy_h == h) return true;
    src_srv_uv.Reset();
    src_srv_y.Reset();
    vp_in_view.Reset();
    src_copy.Reset();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = for_cs ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_DECODER;
    if (FAILED(dev_ref->CreateTexture2D(&td, NULL, &src_copy))) return false;
    if (for_cs) {
      D3D11_SHADER_RESOURCE_VIEW_DESC sy = {}, suv = {};
      sy.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sy.Format = DXGI_FORMAT_R8_UNORM;
      sy.Texture2D.MipLevels = 1;
      suv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      suv.Format = DXGI_FORMAT_R8G8_UNORM;
      suv.Texture2D.MipLevels = 1;
      if (FAILED(dev_ref->CreateShaderResourceView(src_copy.Get(), &sy, &src_srv_y)) ||
          FAILED(dev_ref->CreateShaderResourceView(src_copy.Get(), &suv, &src_srv_uv))) {
        src_copy.Reset();
        return false;
      }
    }
    src_copy_w = w;
    src_copy_h = h;
    return true;
  }

  bool write_nv12(ID3D11DeviceContext *ctx, ID3D11Texture2D *src_nv12, UINT src_sub,
                  int src_w, int src_h, LONGLONG pts, LONGLONG dur, const int *place) {
    if (!enc || !writer || !src_nv12) return false;
    if (place && !use_cs) return false;
    if (!drain_ready(false)) return false;
    if ((int)inflight.size() >= (int)pool.size()) {
      if (!drain_ready(true)) return false;
    }
    int idx = next_slot;
    Slot &s = pool[(size_t)idx];
    if (s.in_flight) {
      if (!drain_ready(true)) return false;
    }

    D3D11_TEXTURE2D_DESC sd = {};
    src_nv12->GetDesc(&sd);

    if (!place && src_w == out_w && src_h == out_h && (int)sd.Width >= out_w && (int)sd.Height >= out_h) {
      D3D11_BOX cbox = {0, 0, 0, (UINT)out_w, (UINT)out_h, 1};
      ctx->CopySubresourceRegion(s.tex.Get(), 0, 0, 0, 0, src_nv12, src_sub, &cbox);
    } else if (use_cs) {
      if (!ensure_src_copy(sd.Width, sd.Height, true)) return false;
      D3D11_BOX cbox = {0, 0, 0, sd.Width, sd.Height, 1};
      ctx->CopySubresourceRegion(src_copy.Get(), 0, 0, 0, 0, src_nv12, src_sub, &cbox);

      D3D11_MAPPED_SUBRESOURCE mp = {};
      if (FAILED(ctx->Map(cs_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return false;
      const int whole[8] = {0, 0, src_w, src_h, 0, 0, out_w, out_h};
      const int *r = place ? place : whole;
      int32_t params[12] = {src_w, src_h, out_w, out_h, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]};
      memcpy(mp.pData, params, sizeof params);
      ctx->Unmap(cs_cb.Get(), 0);

      ID3D11ShaderResourceView *srvs[2] = {src_srv_y.Get(), src_srv_uv.Get()};
      ID3D11UnorderedAccessView *uavs[2] = {s.uav_y.Get(), s.uav_uv.Get()};
      ID3D11Buffer *cbs[1] = {cs_cb.Get()};
      ctx->CSSetShader(cs.Get(), NULL, 0);
      ctx->CSSetShaderResources(0, 2, srvs);
      ctx->CSSetUnorderedAccessViews(0, 2, uavs, NULL);
      ctx->CSSetConstantBuffers(0, 1, cbs);
      ctx->Dispatch(((UINT)out_w / 2 + 15) / 16, ((UINT)out_h / 2 + 15) / 16, 1);
      ID3D11ShaderResourceView *ns[2] = {NULL, NULL};
      ID3D11UnorderedAccessView *nu[2] = {NULL, NULL};
      ctx->CSSetShaderResources(0, 2, ns);
      ctx->CSSetUnorderedAccessViews(0, 2, nu, NULL);
      ctx->CSSetShader(NULL, NULL, 0);
    } else {
      if (!init_vp(dev_ref.Get(), ctx, (int)sd.Width, (int)sd.Height)) return false;
      if (!ensure_src_copy(sd.Width, sd.Height, false)) return false;
      D3D11_BOX cbox = {0, 0, 0, sd.Width, sd.Height, 1};
      ctx->CopySubresourceRegion(src_copy.Get(), 0, 0, 0, 0, src_nv12, src_sub, &cbox);
      if (!vp_in_view) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(vdev->CreateVideoProcessorInputView(src_copy.Get(), vpenum.Get(), &ivd, &vp_in_view))) return false;
      }
      RECT sr = {0, 0, src_w, src_h};
      RECT dr = {0, 0, out_w, out_h};
      vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &sr);
      vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dr);
      vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dr);
      D3D11_VIDEO_PROCESSOR_STREAM strm = {};
      strm.Enable = TRUE;
      strm.pInputSurface = vp_in_view.Get();
      if (FAILED(vctx->VideoProcessorBlt(vp.Get(), s.ov.Get(), 0, 1, &strm))) return false;
    }

    NV_ENC_MAP_INPUT_RESOURCE mir = {};
    mir.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mir.registeredResource = s.reg;
    if (fn.nvEncMapInputResource(enc, &mir) != NV_ENC_SUCCESS) return false;
    s.mapped = mir.mappedResource;

    NV_ENC_PIC_PARAMS pp = {};
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputWidth = (uint32_t)out_w;
    pp.inputHeight = (uint32_t)out_h;
    pp.inputBuffer = s.mapped;
    pp.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.outputBitstream = s.bs;
    pp.completionEvent = s.evt;
    pp.inputTimeStamp = (uint64_t)pts;
    pp.inputDuration = (uint64_t)dur;

    NVENCSTATUS st = fn.nvEncEncodePicture(enc, &pp);
    if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
      fn.nvEncUnmapInputResource(enc, s.mapped);
      s.mapped = NULL;
      return false;
    }
    s.in_flight = true;
    next_slot = (idx + 1) % (int)pool.size();
    inflight.push_back(idx);
    if (use_dts) input_pts.push_back(pts);
    return true;
  }

  bool write_audio_sample(IMFSample *sample) {
    if (!audio_ok || !sample || !writer) return true;
    if (pts_offset > 0) {
      LONGLONG t = 0;
      if (SUCCEEDED(sample->GetSampleTime(&t))) sample->SetSampleTime(t + pts_offset);
    }
    return SUCCEEDED(writer->WriteSample(audio_stream, sample));
  }

  // Cancelling still flushes and waits for the frames in flight before their buffers are freed; their output is
  // dropped and the file is not finalized.
  uint64_t finish(bool cancel) {
    bool drain_ok = true;
    discard = cancel;
    if (enc) {
      NV_ENC_PIC_PARAMS eos = {};
      eos.version = NV_ENC_PIC_PARAMS_VER;
      eos.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
      eos.completionEvent = eos_evt;
      fn.nvEncEncodePicture(enc, &eos);
      while (!inflight.empty()) {
        if (!drain_ready(true)) {
          drain_ok = false;
          break;
        }
      }
      if (eos_evt) WaitForSingleObject(eos_evt, 5000);
    }
    HRESULT hr = E_FAIL;
    if (writer) {
      if (!cancel && drain_ok) hr = writer->Finalize();
      writer.Reset();
    }
    cleanup_nvenc();
    if (cancel || !drain_ok || FAILED(hr)) {
      DeleteFileW(out_path.c_str());
      return 0;
    }
    return nv_file_size(out_path);
  }
};

NvEncExporter::NvEncExporter() : impl(std::make_unique<Impl>()) {}
NvEncExporter::~NvEncExporter() = default;

bool NvEncExporter::open(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::wstring &out_path,
                         NvEncCodec codec, int src_w, int src_h, int out_w, int out_h, int fps, int cq,
                         bool want_audio, bool cropping, int max_bps) {
  return impl->open(dev, ctx, out_path, codec, src_w, src_h, out_w, out_h, fps, cq, want_audio, cropping, max_bps);
}

bool NvEncExporter::write_nv12(ID3D11DeviceContext *ctx, ID3D11Texture2D *src_nv12, UINT src_sub,
                               int src_w, int src_h, LONGLONG pts, LONGLONG dur, const int *place) {
  return impl->write_nv12(ctx, src_nv12, src_sub, src_w, src_h, pts, dur, place);
}

bool NvEncExporter::write_audio_sample(IMFSample *sample) { return impl->write_audio_sample(sample); }

uint64_t NvEncExporter::finish(bool cancel) { return impl->finish(cancel); }

bool NvEncExporter::has_audio() const { return impl->audio_ok; }

const char *NvEncExporter::codec_name() const { return impl->codec.c_str(); }
