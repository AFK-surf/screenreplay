#import <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "replay_mac_common.h"
#include "wsola.h"

__asm__(".linker_option \"-framework\", \"AudioToolbox\"");

namespace {

struct RpKept {
  std::string path;
  int fd = -1;
  uint64_t used = 0;
};

struct RpPlayState {
  RpKept kept[6];
  std::mutex mu;
  uint64_t clock = 0;
  std::vector<std::string> warmed;
  std::vector<std::string> warm_todo;
  std::condition_variable warm_wake;
  bool warm_started = false;
};

static RpPlayState &play_state() {
  static RpPlayState *s = new RpPlayState();
  return *s;
}

static int rp_play_open_fd(const char *utf8) {
  if (!utf8 || !utf8[0]) return -1;
  int fd = open(utf8, O_RDONLY);
  if (fd >= 0) {
    struct stat st;
    if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
      close(fd);
      return -1;
    }
  }
  return fd;
}

static bool rp_kept_put(RpPlayState &st, const std::string &path, int fd) {
  int slot = 0;
  for (int i = 0; i < 6; i++) {
    if (st.kept[i].fd >= 0 && st.kept[i].path == path) return false;
    if (st.kept[i].fd < 0) {
      slot = i;
      break;
    }
    if (st.kept[i].used < st.kept[slot].used) slot = i;
  }
  if (st.kept[slot].fd >= 0) close(st.kept[slot].fd);
  st.kept[slot].path = path;
  st.kept[slot].fd = fd;
  st.kept[slot].used = ++st.clock;
  return true;
}

static std::atomic<int64_t> rp_warm_gen{0};

static void rp_warm_loop() {
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
  RpPlayState &st = play_state();
  std::vector<uint8_t> buf(1 << 20);
  for (;;) {
    std::string p;
    int64_t gen = 0;
    {
      std::unique_lock<std::mutex> lock(st.mu);
      st.warm_wake.wait(lock, [&] { return !st.warm_todo.empty(); });
      p = st.warm_todo.back();
      st.warm_todo.pop_back();
      gen = rp_warm_gen.load();
    }
    int fd = rp_play_open_fd(p.c_str());
    if (fd < 0) continue;
    off_t off = 0;
    while (rp_warm_gen.load() == gen) {
      ssize_t got = pread(fd, buf.data(), buf.size(), off);
      if (got < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (got == 0) break;
      off += got;
    }
    bool kept = false;
    {
      std::lock_guard<std::mutex> lock(st.mu);
      if (rp_warm_gen.load() == gen) kept = rp_kept_put(st, p, fd);
    }
    if (!kept) close(fd);
  }
}

}

extern "C" rp_buf_t rp_play_read(const uint8_t *path, int64_t path_len, double offset, int32_t length) {
  if (length <= 0) return rp_buf_empty();
  std::string p = rp_str(path, path_len);
  if (p.empty()) return rp_buf_empty();

  rp_buf_t out = rp_buf_alloc((size_t)length);
  if (!out) return NULL;
  int32_t total = 0;
  {
    RpPlayState &st = play_state();
    std::lock_guard<std::mutex> lock(st.mu);
    int fd = -1;
    for (int i = 0; i < 6; i++) {
      if (st.kept[i].fd >= 0 && st.kept[i].path == p) {
        fd = st.kept[i].fd;
        st.kept[i].used = ++st.clock;
        break;
      }
    }
    if (fd < 0) {
      int o = rp_play_open_fd(p.c_str());
      if (o >= 0) {
        rp_kept_put(st, p, o);
        fd = o;
      }
    }
    if (fd >= 0) {
      off_t off = offset > 0.0 ? (off_t)offset : 0;
      while (total < length) {
        ssize_t got = pread(fd, out + total, (size_t)(length - total), off + total);
        if (got < 0) {
          if (errno == EINTR) continue;
          total = 0;
          break;
        }
        if (got == 0) break;
        total += (int32_t)got;
      }
    }
  }
  if (total != length) rp_buf_set_len(out, (size_t)total);
  return out;
}

extern "C" void rp_play_warm(const uint8_t *path, int64_t path_len) {
  std::string p = rp_str(path, path_len);
  if (p.empty()) return;
  RpPlayState &st = play_state();
  std::lock_guard<std::mutex> lock(st.mu);
  for (const auto &w : st.warmed) {
    if (w == p) return;
  }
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
  st.warm_wake.notify_one();
}

extern "C" void rp_play_release(void) {
  RpPlayState &st = play_state();
  std::lock_guard<std::mutex> lock(st.mu);
  for (auto &k : st.kept) {
    if (k.fd >= 0) close(k.fd);
    k.fd = -1;
    k.path.clear();
    k.used = 0;
  }
  st.warmed.clear();
  st.warm_todo.clear();
  rp_warm_gen.fetch_add(1);
}

namespace {

static const OSStatus kRpNeedMoreInput = 0x52504D49;  // 'RPMI'

static void rp_push_descr_len(std::vector<uint8_t> &b, uint32_t len) {
  b.push_back((uint8_t)(0x80 | ((len >> 21) & 0x7F)));
  b.push_back((uint8_t)(0x80 | ((len >> 14) & 0x7F)));
  b.push_back((uint8_t)(0x80 | ((len >> 7) & 0x7F)));
  b.push_back((uint8_t)(len & 0x7F));
}

// Build ISO/IEC 14496-1 ES_Descr payload from raw AudioSpecificConfig bytes for kAudioConverterDecompressionMagicCookie.
static std::vector<uint8_t> rp_make_esds_cookie(const uint8_t *asc, size_t asc_len) {
  std::vector<uint8_t> dec_spec;
  dec_spec.push_back(0x05);  // DecSpecificInfoTag
  rp_push_descr_len(dec_spec, (uint32_t)asc_len);
  dec_spec.insert(dec_spec.end(), asc, asc + asc_len);

  std::vector<uint8_t> dec_cfg;
  dec_cfg.push_back(0x04);  // DecoderConfigDescrTag
  rp_push_descr_len(dec_cfg, (uint32_t)(13 + dec_spec.size()));
  dec_cfg.push_back(0x40);  // Audio ISO/IEC 14496-3
  dec_cfg.push_back(0x15);  // AudioStream (0x05 << 2 | 0x01)
  dec_cfg.push_back(0x00);
  dec_cfg.push_back(0x00);
  dec_cfg.push_back(0x00);  // bufferSizeDB
  for (int i = 0; i < 8; i++) dec_cfg.push_back(0x00);  // maxBitrate + avgBitrate
  dec_cfg.insert(dec_cfg.end(), dec_spec.begin(), dec_spec.end());

  std::vector<uint8_t> sl_cfg;
  sl_cfg.push_back(0x06);  // SLConfigDescrTag
  rp_push_descr_len(sl_cfg, 1);
  sl_cfg.push_back(0x02);  // predefined = 2

  std::vector<uint8_t> esds;
  esds.push_back(0x03);  // ES_DescrTag
  rp_push_descr_len(esds, (uint32_t)(3 + dec_cfg.size() + sl_cfg.size()));
  esds.push_back(0x00);
  esds.push_back(0x00);  // ES_ID = 0
  esds.push_back(0x00);  // flags = 0
  esds.insert(esds.end(), dec_cfg.begin(), dec_cfg.end());
  esds.insert(esds.end(), sl_cfg.begin(), sl_cfg.end());
  return esds;
}

struct RpAac {
  AudioConverterRef conv = nullptr;
  int rate = 48000;
  int channels = 2;
  uint32_t frames_per_packet = 1024;
  double phase = 0.0;
  int16_t last_l = 0, last_r = 0;
  bool have_last = false;
  std::vector<int16_t> decode_buf;
};

struct RpAacFeedCtx {
  const uint8_t *data;
  UInt32 len;
  UInt32 channels;
  bool fed;
  AudioStreamPacketDescription desc;
};

static OSStatus rp_aac_input_proc(AudioConverterRef,
                                  UInt32 *ioNumberDataPackets,
                                  AudioBufferList *ioData,
                                  AudioStreamPacketDescription **outDataPacketDescription,
                                  void *inUserData) {
  RpAacFeedCtx *ctx = (RpAacFeedCtx *)inUserData;
  if (ctx->fed || ctx->len == 0) {
    *ioNumberDataPackets = 0;
    return kRpNeedMoreInput;
  }
  ctx->fed = true;
  *ioNumberDataPackets = 1;
  ioData->mBuffers[0].mNumberChannels = ctx->channels;
  ioData->mBuffers[0].mDataByteSize = ctx->len;
  ioData->mBuffers[0].mData = (void *)ctx->data;
  if (outDataPacketDescription) {
    ctx->desc.mStartOffset = 0;
    ctx->desc.mVariableFramesInPacket = 0;
    ctx->desc.mDataByteSize = ctx->len;
    *outDataPacketDescription = &ctx->desc;
  }
  return noErr;
}

static std::vector<RpAac *> rp_aacs;

static RpAac *rp_aac_of(int32_t h) {
  return h >= 1 && h <= (int32_t)rp_aacs.size() ? rp_aacs[(size_t)(h - 1)] : nullptr;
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

}

extern "C" int32_t rp_aac_open(const uint8_t *asc, int64_t asc_len, int32_t rate, int32_t channels) {
  int32_t n = (asc && asc_len > 0) ? (int32_t)asc_len : 0;
  if (n <= 0 || rate <= 0 || channels <= 0) return 0;

  std::vector<uint8_t> cookie = rp_make_esds_cookie((const uint8_t *)asc, (size_t)n);

  AudioStreamBasicDescription in_asbd = {};
  in_asbd.mFormatID = kAudioFormatMPEG4AAC;
  UInt32 info_size = sizeof(in_asbd);
  OSStatus info_st = AudioFormatGetProperty(kAudioFormatProperty_FormatInfo,
                                            (UInt32)cookie.size(), cookie.data(),
                                            &info_size, &in_asbd);
  if (info_st != noErr || in_asbd.mSampleRate <= 0 || in_asbd.mChannelsPerFrame == 0) {
    memset(&in_asbd, 0, sizeof(in_asbd));
    in_asbd.mSampleRate = (Float64)rate;
    in_asbd.mFormatID = kAudioFormatMPEG4AAC;
    in_asbd.mChannelsPerFrame = (UInt32)channels;
    in_asbd.mFramesPerPacket = 1024;
  }

  int actual_rate = in_asbd.mSampleRate > 0 ? (int)(in_asbd.mSampleRate + 0.5) : rate;
  int actual_ch = in_asbd.mChannelsPerFrame > 0 ? (int)in_asbd.mChannelsPerFrame : channels;
  uint32_t fpp = in_asbd.mFramesPerPacket > 0 ? in_asbd.mFramesPerPacket : 1024;

  AudioStreamBasicDescription out_asbd = {};
  out_asbd.mSampleRate = (Float64)actual_rate;
  out_asbd.mFormatID = kAudioFormatLinearPCM;
  out_asbd.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
  out_asbd.mBytesPerPacket = (UInt32)(actual_ch * 2);
  out_asbd.mFramesPerPacket = 1;
  out_asbd.mBytesPerFrame = (UInt32)(actual_ch * 2);
  out_asbd.mChannelsPerFrame = (UInt32)actual_ch;
  out_asbd.mBitsPerChannel = 16;

  AudioConverterRef conv = nullptr;
  if (AudioConverterNew(&in_asbd, &out_asbd, &conv) != noErr || !conv) return 0;

  OSStatus cookie_st = AudioConverterSetProperty(conv, kAudioConverterDecompressionMagicCookie,
                                                 (UInt32)cookie.size(), cookie.data());
  if (cookie_st != noErr) {
    // Fallback: some AudioConverter configurations accept raw AudioSpecificConfig directly
    cookie_st = AudioConverterSetProperty(conv, kAudioConverterDecompressionMagicCookie,
                                          (UInt32)n, (const void *)asc);
    if (cookie_st != noErr) {
      AudioConverterDispose(conv);
      return 0;
    }
  }

  RpAac *a = new RpAac();
  a->conv = conv;
  a->rate = actual_rate;
  a->channels = actual_ch;
  a->frames_per_packet = fpp;
  a->decode_buf.resize((size_t)fpp * 4 * (size_t)actual_ch);

  for (size_t i = 0; i < rp_aacs.size(); i++) {
    if (!rp_aacs[i]) {
      rp_aacs[i] = a;
      return (int32_t)i + 1;
    }
  }
  rp_aacs.push_back(a);
  return (int32_t)rp_aacs.size();
}

extern "C" rp_buf_t rp_aac_decode(int32_t h, const uint8_t *data, int64_t data_len) {
  RpAac *a = rp_aac_of(h);
  std::vector<int16_t> pcm;
  int32_t n = (data && data_len > 0) ? (int32_t)data_len : 0;
  if (a && a->conv && n > 0) {
    RpAacFeedCtx ctx = {(const uint8_t *)data, (UInt32)n, (UInt32)a->channels, false, {}};
    for (int guard = 0; guard < 4; guard++) {
      UInt32 want_frames = a->frames_per_packet;
      AudioBufferList abl = {};
      abl.mNumberBuffers = 1;
      abl.mBuffers[0].mNumberChannels = (UInt32)a->channels;
      abl.mBuffers[0].mDataByteSize = want_frames * (UInt32)(a->channels * 2);
      abl.mBuffers[0].mData = a->decode_buf.data();

      OSStatus st = AudioConverterFillComplexBuffer(a->conv, rp_aac_input_proc, &ctx, &want_frames, &abl, nullptr);
      if (want_frames > 0) {
        rp_aac_to48(a, a->decode_buf.data(), (size_t)want_frames, pcm);
      }
      if (st != noErr || ctx.fed) break;
    }
  }
  return rp_bytes_from(pcm.data(), pcm.size() * sizeof(int16_t));
}

extern "C" void rp_aac_reset(int32_t h) {
  RpAac *a = rp_aac_of(h);
  if (!a) return;
  if (a->conv) AudioConverterReset(a->conv);
  a->phase = 0.0;
  a->have_last = false;
}

extern "C" void rp_aac_release_all(void) {
  for (auto &a : rp_aacs) {
    if (!a) continue;
    if (a->conv) AudioConverterDispose(a->conv);
    delete a;
    a = nullptr;
  }
}

extern "C" void rp_aac_close(int32_t h) {
  RpAac *a = rp_aac_of(h);
  if (!a) return;
  if (a->conv) AudioConverterDispose(a->conv);
  delete a;
  rp_aacs[(size_t)(h - 1)] = nullptr;
}

namespace {

static std::vector<Wsola *> rp_tss;

static Wsola *rp_ts_of(int32_t h) {
  return h >= 1 && h <= (int32_t)rp_tss.size() ? rp_tss[(size_t)(h - 1)] : nullptr;
}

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
  rp_tss[(size_t)(h - 1)] = nullptr;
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
  return rp_bytes_from(out.data(), out.size() * sizeof(int16_t));
}

extern "C" double rp_ts_lag(int32_t h) {
  Wsola *t = rp_ts_of(h);
  if (!t) return 0;
  return (double)t->l.size() - t->pos - Wsola::HS * (1.0 - t->rate);
}
