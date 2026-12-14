#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <stdint.h>
#include <math.h>
#include <string.h>
#include <vector>
#include <string>
#include <atomic>
#include <thread>
#include "rp_buf.h"
#include "wsola.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "ole32.lib")

struct RpKept {
  std::string path;
  HANDLE h;
  ULONGLONG used;
};

struct RpPlayState {
  RpKept kept[6] = {};
  SRWLOCK lock = SRWLOCK_INIT;
  ULONGLONG clock = 0;
  std::vector<std::string> warmed;
  std::vector<std::string> warm_todo;
  CONDITION_VARIABLE warm_wake = CONDITION_VARIABLE_INIT;
  bool warm_started = false;
};

static RpPlayState &play_state() {
  static RpPlayState *s = new RpPlayState();
  return *s;
}

static std::atomic<LONG> rp_warm_gen{0};

static HANDLE rp_play_open(const char *utf8) {
  int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
  if (n <= 0) return INVALID_HANDLE_VALUE;
  std::wstring w(n, L' ');
  MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &w[0], n);
  return CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static bool rp_kept_put(RpPlayState &st, const std::string &path, HANDLE h) {
  int slot = 0;
  for (int i = 0; i < 6; i++) {
    if (st.kept[i].h && st.kept[i].path == path) return false;
    if (!st.kept[i].h) {
      slot = i;
      break;
    }
    if (st.kept[i].used < st.kept[slot].used) slot = i;
  }
  if (st.kept[slot].h) CloseHandle(st.kept[slot].h);
  st.kept[slot].path = path;
  st.kept[slot].h = h;
  st.kept[slot].used = ++st.clock;
  return true;
}

extern "C" rp_buf_t rp_play_read(const uint8_t *path, int64_t path_len, double offset, int32_t length) {
  if (length <= 0) return rp_buf_empty();
  rp_buf_t out = rp_buf_alloc((size_t)length);
  if (!out) return NULL;
  std::string p = rp_str(path, path_len);
  RpPlayState &st = play_state();
  HANDLE h = nullptr;
  AcquireSRWLockExclusive(&st.lock);
  for (int i = 0; i < 6; i++) {
    if (st.kept[i].h && st.kept[i].path == p) {
      h = st.kept[i].h;
      st.kept[i].used = ++st.clock;
      break;
    }
  }
  if (!h) {
    HANDLE o = rp_play_open(p.c_str());
    if (o != INVALID_HANDLE_VALUE) {
      rp_kept_put(st, p, o);
      h = o;
    }
  }
  DWORD got = 0;
  if (h) {
    OVERLAPPED at = {};
    ULONGLONG off = offset > 0.0 ? (ULONGLONG)offset : 0;
    at.Offset = (DWORD)off;
    at.OffsetHigh = (DWORD)(off >> 32);
    if (!ReadFile(h, out, (DWORD)length, &got, &at)) got = 0;
  }
  ReleaseSRWLockExclusive(&st.lock);
  if ((int32_t)got != length) rp_buf_set_len(out, (size_t)got);
  return out;
}

static void rp_warm_loop() {
  RpPlayState &st = play_state();
  std::vector<uint8_t> buf(1 << 20);
  for (;;) {
    AcquireSRWLockExclusive(&st.lock);
    while (st.warm_todo.empty()) SleepConditionVariableSRW(&st.warm_wake, &st.lock, INFINITE, 0);
    std::string p = st.warm_todo.back();
    st.warm_todo.pop_back();
    LONG gen = rp_warm_gen.load();
    ReleaseSRWLockExclusive(&st.lock);
    HANDLE h = rp_play_open(p.c_str());
    if (h == INVALID_HANDLE_VALUE) continue;
    DWORD got = 0;
    while (rp_warm_gen.load() == gen && ReadFile(h, buf.data(), (DWORD)buf.size(), &got, nullptr) && got > 0) {
    }
    AcquireSRWLockExclusive(&st.lock);
    bool kept = false;
    if (rp_warm_gen.load() == gen) kept = rp_kept_put(st, p, h);
    ReleaseSRWLockExclusive(&st.lock);
    if (!kept) CloseHandle(h);
  }
}

extern "C" void rp_play_warm(const uint8_t *path, int64_t path_len) {
  std::string p = rp_str(path, path_len);
  RpPlayState &st = play_state();
  AcquireSRWLockExclusive(&st.lock);
  bool there = false;
  for (auto &w : st.warmed) there = there || w == p;
  if (!there) {
    st.warmed.push_back(p);
    if (st.warmed.size() > 64) st.warmed.erase(st.warmed.begin());
    st.warm_todo.push_back(p);
    if (st.warm_todo.size() > 3) st.warm_todo.erase(st.warm_todo.begin());
    rp_warm_gen.fetch_add(1);
    if (!st.warm_started) {
      st.warm_started = true;
      try {
        std::thread(rp_warm_loop).detach();
      } catch (...) {
        st.warm_started = false;
        st.warm_todo.clear();
      }
    }
    WakeConditionVariable(&st.warm_wake);
  }
  ReleaseSRWLockExclusive(&st.lock);
}

extern "C" void rp_play_release(void) {
  RpPlayState &st = play_state();
  AcquireSRWLockExclusive(&st.lock);
  for (auto &k : st.kept) {
    if (k.h) CloseHandle(k.h);
    k.h = nullptr;
    k.path.clear();
    k.used = 0;
  }
  st.warmed.clear();
  st.warm_todo.clear();
  rp_warm_gen.fetch_add(1);
  ReleaseSRWLockExclusive(&st.lock);
}

struct RpAac {
  IMFTransform *mft;
  int rate, channels;
  bool own_samples;
  DWORD out_size;
  double phase;
  int16_t last_l, last_r;
  bool have_last;
};

static std::vector<RpAac *> rp_aacs;

static RpAac *rp_aac_of(int32_t h) {
  return h >= 1 && h <= (int32_t)rp_aacs.size() ? rp_aacs[h - 1] : nullptr;
}

extern "C" int32_t rp_aac_open(const uint8_t *asc, int64_t asc_len, int32_t rate, int32_t channels) {
  int32_t n = (asc && asc_len > 0) ? (int32_t)asc_len : 0;
  if (n <= 0 || rate <= 0 || channels <= 0) return 0;
  // Initialize COM/MF once on the UI thread to avoid refcount leaks across decoder lifetimes.
  static int started = 0;
  if (started == 0) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)co;
    started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)) ? 1 : -1;
  }
  if (started < 0) return 0;
  IMFTransform *mft = nullptr;
  if (FAILED(CoCreateInstance(CLSID_CMSAACDecMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft)))) return 0;
  IMFMediaType *in = nullptr, *out = nullptr;
  bool ok = SUCCEEDED(MFCreateMediaType(&in));
  if (ok) {
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
    in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    in->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    in->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    // (HEAACWAVEINFO's fields after its WAVEFORMATEX: raw payload, profile unknown; then the AudioSpecificConfig)
    std::vector<uint8_t> ud(12 + n, 0);
    ud[2] = 0xFE;
    memcpy(ud.data() + 12, asc, n);
    in->SetBlob(MF_MT_USER_DATA, ud.data(), (UINT32)ud.size());
    ok = SUCCEEDED(mft->SetInputType(0, in, 0));
  }
  if (ok) ok = SUCCEEDED(MFCreateMediaType(&out));
  if (ok) {
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
    out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    out->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, (UINT32)(channels * 2));
    out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(rate * channels * 2));
    ok = SUCCEEDED(mft->SetOutputType(0, out, 0));
  }
  MFT_OUTPUT_STREAM_INFO info = {};
  if (ok) ok = SUCCEEDED(mft->GetOutputStreamInfo(0, &info));
  if (in) in->Release();
  if (out) out->Release();
  if (!ok) {
    mft->Release();
    return 0;
  }
  mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  RpAac *a = new RpAac();
  a->mft = mft;
  a->rate = rate;
  a->channels = channels;
  a->own_samples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
  a->out_size = info.cbSize > 0 ? info.cbSize : 1024 * 8 * 2;
  for (size_t i = 0; i < rp_aacs.size(); i++) {
    if (!rp_aacs[i]) {
      rp_aacs[i] = a;
      return (int32_t)i + 1;
    }
  }
  rp_aacs.push_back(a);
  return (int32_t)rp_aacs.size();
}

static void rp_aac_to48(RpAac *a, const int16_t *s, size_t frames, std::vector<int16_t> &to) {
  int ch = a->channels;
  if (a->rate == 48000) {
    for (size_t i = 0; i < frames; i++) {
      to.push_back(s[i * ch]);
      to.push_back(ch > 1 ? s[i * ch + 1] : s[i * ch]);
    }
    return;
  }
  double step = (double)a->rate / 48000.0;
  for (size_t i = 0; i < frames; i++) {
    int16_t l = s[i * ch], r = ch > 1 ? s[i * ch + 1] : s[i * ch];
    if (!a->have_last) {
      a->last_l = l;
      a->last_r = r;
      a->have_last = true;
      continue;
    }
    while (a->phase < 1.0) {
      double f = a->phase;
      to.push_back((int16_t)(a->last_l + (l - a->last_l) * f));
      to.push_back((int16_t)(a->last_r + (r - a->last_r) * f));
      a->phase += step;
    }
    a->phase -= 1.0;
    a->last_l = l;
    a->last_r = r;
  }
}

static bool rp_aac_drain(RpAac *a, std::vector<int16_t> &to) {
  for (int guard = 0; guard < 64; guard++) {
    MFT_OUTPUT_DATA_BUFFER ob = {};
    IMFSample *mine = nullptr;
    if (!a->own_samples) {
      IMFMediaBuffer *buf = nullptr;
      if (FAILED(MFCreateSample(&mine)) || FAILED(MFCreateMemoryBuffer(a->out_size, &buf))) {
        if (mine) mine->Release();
        return false;
      }
      mine->AddBuffer(buf);
      buf->Release();
      ob.pSample = mine;
    }
    DWORD status = 0;
    HRESULT hr = a->mft->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    IMFSample *got = ob.pSample;
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
      if (got) got->Release();
      return true;
    }
    if (FAILED(hr)) {
      if (got) got->Release();
      return false;
    }
    if (got) {
      IMFMediaBuffer *buf = nullptr;
      if (SUCCEEDED(got->ConvertToContiguousBuffer(&buf))) {
        BYTE *p = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
          rp_aac_to48(a, (const int16_t *)p, len / (2 * a->channels), to);
          buf->Unlock();
        }
        buf->Release();
      }
      got->Release();
    }
  }
  return true;
}

extern "C" rp_buf_t rp_aac_decode(int32_t h, const uint8_t *data, int64_t data_len) {
  RpAac *a = rp_aac_of(h);
  std::vector<int16_t> pcm;
  int32_t n = (data && data_len > 0) ? (int32_t)data_len : 0;
  if (a && n > 0) {
    IMFSample *s = nullptr;
    IMFMediaBuffer *buf = nullptr;
    if (SUCCEEDED(MFCreateSample(&s)) && SUCCEEDED(MFCreateMemoryBuffer((DWORD)n, &buf))) {
      BYTE *p = nullptr;
      if (SUCCEEDED(buf->Lock(&p, nullptr, nullptr))) {
        memcpy(p, data, n);
        buf->Unlock();
        buf->SetCurrentLength((DWORD)n);
        s->AddBuffer(buf);
        HRESULT hr = a->mft->ProcessInput(0, s, 0);
        if (hr == MF_E_NOTACCEPTING) {
          rp_aac_drain(a, pcm);
          hr = a->mft->ProcessInput(0, s, 0);
        }
        if (SUCCEEDED(hr)) rp_aac_drain(a, pcm);
      }
    }
    if (buf) buf->Release();
    if (s) s->Release();
  }
  return rp_buf_from(pcm.data(), pcm.size() * 2);
}

extern "C" void rp_aac_reset(int32_t h) {
  RpAac *a = rp_aac_of(h);
  if (!a) return;
  a->mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
  a->phase = 0;
  a->have_last = false;
}

extern "C" void rp_aac_release_all(void) {
  for (auto &a : rp_aacs) {
    if (!a) continue;
    a->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    a->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    a->mft->Release();
    delete a;
    a = nullptr;
  }
}

extern "C" void rp_aac_close(int32_t h) {
  RpAac *a = rp_aac_of(h);
  if (!a) return;
  a->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
  a->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
  a->mft->Release();
  delete a;
  rp_aacs[h - 1] = nullptr;
}

static std::vector<Wsola *> rp_tss;

static Wsola *rp_ts_of(int32_t h) {
  return h >= 1 && h <= (int32_t)rp_tss.size() ? rp_tss[h - 1] : nullptr;
}

extern "C" int32_t rp_ts_open(double rate) {
  double clamped = rate < 0.25 ? 0.25 : (rate > 8.0 ? 8.0 : rate);
  Wsola *t = new Wsola(clamped);
  for (size_t i = 0; i < rp_tss.size(); i++) {
    if (!rp_tss[i]) {
      rp_tss[i] = t;
      return (int32_t)i + 1;
    }
  }
  rp_tss.push_back(t);
  return (int32_t)rp_tss.size();
}

extern "C" void rp_ts_close(int32_t h) {
  Wsola *t = rp_ts_of(h);
  if (!t) return;
  delete t;
  rp_tss[h - 1] = nullptr;
}

extern "C" rp_buf_t rp_ts_feed(int32_t h, const uint8_t *data, int64_t data_len, int32_t from, int32_t flush) {
  Wsola *t = rp_ts_of(h);
  std::vector<int16_t> out;
  if (t) {
    int32_t n = (data && data_len > 0) ? (int32_t)data_len : 0;
    if (from < 0) from = 0;
    const int16_t *p = (data && from < n) ? (const int16_t *)(data + from) : nullptr;
    long frames = (p && from < n) ? (n - from) / 4 : 0;
    t->feed(p, frames, flush != 0, out);
  }
  return rp_buf_from(out.data(), out.size() * 2);
}

// Buffered input frames ahead of the WSOLA output midpoint (HS * (1 - rate) corrects for Hann window center).
extern "C" double rp_ts_lag(int32_t h) {
  Wsola *t = rp_ts_of(h);
  if (!t) return 0;
  return (double)t->l.size() - t->pos - Wsola::HS * (1.0 - t->rate);
}
