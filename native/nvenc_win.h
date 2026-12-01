#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <mfidl.h>
#include <stdint.h>
#include <memory>
#include <string>

enum class NvEncCodec {
  Hevc = 0,
  H264 = 1,
  Av1 = 3,
};

struct NvEncExporter {
  struct Impl;
  std::unique_ptr<Impl> impl;

  NvEncExporter();
  ~NvEncExporter();
  NvEncExporter(const NvEncExporter &) = delete;
  NvEncExporter &operator=(const NvEncExporter &) = delete;

  bool open(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::wstring &out_path,
            NvEncCodec codec, int src_w, int src_h, int out_w, int out_h, int fps, int cq, bool want_audio,
            bool cropping = false, int max_bps = 0);
  // place: {sx, sy, sw, sh, dx, dy, dw, dh}, even values; the source rect is drawn into the destination rect and the
  // rest of the frame is black. dw == 0 gives an all-black frame. Needs open(..., cropping = true).
  bool write_nv12(ID3D11DeviceContext *ctx, ID3D11Texture2D *src_nv12, UINT src_sub,
                  int src_w, int src_h, LONGLONG pts, LONGLONG dur, const int *place = nullptr);
  bool write_audio_sample(IMFSample *sample);
  uint64_t finish(bool cancel);
  bool has_audio() const;
  const char *codec_name() const;
};
