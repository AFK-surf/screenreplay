// Drives the shipped replay_gif.cpp with the same plans as new/src/main.pion.
#define NOMINMAX
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <stdio.h>
#include <algorithm>
#include <vector>
#include <string>
#include "rp_buf.h"
extern "C" { rp_buf_t rp_gif_info(const uint8_t *, int64_t); rp_buf_t rp_gif_frame(const uint8_t *, int64_t, int32_t, int32_t); }
int64_t rp_buf_len(const uint8_t *p) { return p ? (int64_t)*(const size_t *)(p - 16) : 0; }
void rp_buf_free(uint8_t *p) { if (p) free(p - 16); }
static double us() { LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return t.QuadPart * 1e6 / f.QuadPart; }
static void put(rp_buf_t b) { size_t n = rp_buf_len(b), o = 0; while (o < n) { int w = _write(1, b + o, (unsigned)std::min<size_t>(n - o, 1 << 20)); if (w <= 0) exit(3); o += w; } }
int main(int c, char **a) {
  _setmode(1, _O_BINARY);
  const uint8_t *p = (const uint8_t *)a[2]; int64_t pl = strlen(a[2]); std::string name = a[3]; bool all = c > 4;
  double t0 = us(); rp_buf_t info = rp_gif_info(p, pl); std::string s((char *)info, rp_buf_len(info));
  std::string lat = "open " + std::to_string((long)(us() - t0));
  int n = (int)std::count(s.begin(), s.end(), ' ') - 1; if (n < 1) { fprintf(stderr, "no frames\n"); return 2; }
  if (name == "info") { printf("%s\n", s.c_str()); return 0; }
  if (name != "play" && name != "cold_end" && name != "thumbs") for (int k = 0; k < n; k++) rp_buf_free(rp_gif_frame(p, pl, k, 0));
  std::vector<int> v; long x = 12345; auto r = [&] { return x = (x * 1103 + 12347) % 1000003; };
  if (name == "play") for (int k = 0; k < n; k++) v.push_back(k);
  if (name == "cold_end") v.push_back(n - 1);
  if (name == "step_back") for (int i = 1; i <= 10; i++) v.push_back(n - 1 - i);
  if (name == "drag_back") for (int k = n - 6; k >= 0; k -= 25) v.push_back(k);
  if (name == "drag_fwd") for (int k = 0; k < n; k += 25) v.push_back(k);
  if (name == "thumbs") for (int k = 0; k < n; k += 25) v.push_back(k);
  if (name == "back7" || name == "back17" || name == "back40") { int d = atoi(name.c_str() + 4); for (int k = n - 6; k >= 0 && v.size() < 45; k -= d) v.push_back(k); }
  if (name == "random") for (int i = 0; i < 12; i++) v.push_back((int)(r() % n));
  if (name == "hover_play") for (int i = 0; i < 6; i++) { v.push_back(n / 2 + i); v.push_back((int)(r() % (n / 14)) * 14); }
  rp_buf_t last = nullptr;
  for (int k : v) { rp_buf_free(last); double t = us(); last = rp_gif_frame(p, pl, k, name == "thumbs" ? 320 : 0); lat += " " + std::to_string((long)(us() - t)); if (all) put(last); }
  if (!all) put(last);
  fprintf(stderr, "%s\n", lat.c_str());
}
