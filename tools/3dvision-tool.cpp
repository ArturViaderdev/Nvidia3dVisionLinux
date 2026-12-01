// 3dvision-tool - helper for the NVIDIA 3D Vision USB emitter on Linux
//
//   3dvision-tool extract-fw <nvstusb.sys | folder> ...   find the emitter firmware in the Windows
//                                                       driver and install it for the layer
//   3dvision-tool status                                is the emitter connected / usable?
//   3dvision-tool upload                                load the firmware now
//   3dvision-tool test [seconds] [hz] [repeat]          drive the glasses without a game
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/config.h"
#include "../src/emitter.h"
#include "../src/spirv_patch.h"

using namespace stereo3d;

static bool ReadAll(const std::string& p, std::vector<uint8_t>& out) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return false;
  out.clear();
  uint8_t buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.insert(out.end(), buf, buf + n);
  fclose(f);
  return true;
}

static void Collect(const std::string& path, std::vector<std::string>& files, int depth = 0) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0) return;
  if (S_ISREG(st.st_mode)) {
    if (st.st_size > 0 && st.st_size < 64 * 1024 * 1024) files.push_back(path);
    return;
  }
  if (!S_ISDIR(st.st_mode) || depth > 8) return;
  DIR* d = opendir(path.c_str());
  if (!d) return;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    Collect(path + "/" + e->d_name, files, depth + 1);
  }
  closedir(d);
}

static void MkdirP(const std::string& dir) {
  for (size_t p = 1; p <= dir.size(); ++p)
    if (p == dir.size() || dir[p] == '/') mkdir(dir.substr(0, p).c_str(), 0755);
}

static int ExtractFw(int argc, char** argv) {
  std::string out = ConfigDir() + "/nvstusb.fw";
  std::vector<std::string> inputs;
  for (int i = 0; i < argc; ++i) {
    if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
    else inputs.push_back(argv[i]);
  }
  if (inputs.empty()) {
    fprintf(stderr, "usage: 3dvision-tool extract-fw <nvstusb.sys | folder with the extracted driver> [-o out.fw]\n");
    return 2;
  }
  std::vector<std::string> files;
  for (auto& in : inputs) Collect(in, files);
  // nvstusb*.sys first
  std::stable_sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) {
    auto score = [](const std::string& s) { return strcasestr(s.c_str(), "nvstusb") ? 0 : strcasestr(s.c_str(), ".sys") ? 1 : 2; };
    return score(a) < score(b);
  });
  for (auto& f : files) {
    std::vector<uint8_t> data, fw;
    if (!ReadAll(f, data)) continue;
    std::string info;
    if (!ExtractFirmware(data, fw, &info)) continue;
    size_t slash = out.find_last_of('/');
    if (slash != std::string::npos) MkdirP(out.substr(0, slash));
    FILE* o = fopen(out.c_str(), "wb");
    if (!o || fwrite(fw.data(), 1, fw.size(), o) != fw.size()) {
      fprintf(stderr, "cannot write %s\n", out.c_str());
      if (o) fclose(o);
      return 1;
    }
    fclose(o);
    printf("%s: %s\nfirmware written to %s (%zu bytes)\n", f.c_str(), info.c_str(), out.c_str(), fw.size());
    return 0;
  }
  fprintf(stderr, "no 3D Vision emitter firmware found in %zu file(s).\n"
                  "It is inside nvstusb.sys from the Windows 3D Vision driver (see README).\n", files.size());
  return 1;
}

static int Status() {
  EmitterInfo info = FindEmitter();
  if (!info.found) {
    printf("emitter: NOT connected (USB 0955:0007 not found)\n");
    return 1;
  }
  printf("emitter: %s, %s\n", info.devPath.c_str(),
         info.endpoints == 0 ? "no firmware loaded yet (it is loaded automatically)" : "firmware loaded");
  bool rw = access(info.devPath.c_str(), R_OK | W_OK) == 0;
  printf("permissions: %s\n", rw ? "OK" : "NO ACCESS -> run: sudo ./install-udev.sh  (then replug the emitter)");
  std::string used;
  std::vector<uint8_t> fw;
  if (LoadFirmwareFile(fw, &used)) printf("firmware file: %s (%zu bytes)\n", used.c_str(), fw.size());
  else printf("firmware file: MISSING -> 3dvision-tool extract-fw <nvstusb.sys>\n");
  return rw ? 0 : 1;
}

static int Upload() {
  Emitter em;
  std::string err;
  if (!em.Open(&err)) {
    fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  printf("emitter ready (firmware loaded)\n");
  return 0;
}

// free-running test: no display sync, just alternate the shutters at `hz`.
// repeat > 1: each eye for `repeat` emitter periods in a row (120 Hz with repeat 2 = the eyes
// alternating at 60 Hz, as the Master System 3-D glasses: the glasses still see a 120 Hz signal)
static int Test(double seconds, double hz, int repeat) {
  if (repeat < 1) repeat = 1;
  Emitter em;
  std::string err;
  if (!em.Open(&err)) {
    fprintf(stderr, "%s\n", err.c_str());
    return 1;
  }
  if (!em.SetRate(hz)) {
    fprintf(stderr, "set rate failed\n");
    return 1;
  }
  printf("glasses running at %.1f Hz for %.0f s (they should darken / flicker slightly).\n"
         "Turn the wheel or press the button on the emitter to test them.\n", hz, seconds);
  if (repeat > 1)
    printf("each eye %d periods in a row: the eyes alternate at %.1f Hz (%.1f Hz per eye)\n", repeat,
           hz / repeat, hz / repeat / 2);
  const double period = 1.0 / hz, start = NowSeconds();
  int eye = 0;
  uint64_t n = 0, errors = 0;
  double nextKeys = start;
  while (NowSeconds() - start < seconds) {
    double target = start + double(n) * period;
    while (NowSeconds() < target) {
      double left = target - NowSeconds();
      if (left > 0.0015) usleep(useconds_t((left - 0.001) * 1e6));
    }
    if (!em.SetEye(eye)) ++errors;
    ++n;
    if (n % uint64_t(repeat) == 0) eye ^= 1;
    if (NowSeconds() >= nextKeys) {
      nextKeys = NowSeconds() + 0.2;
      int w = 0, wp = 0;
      bool b = false;
      if (em.ReadKeys(&w, &wp, &b) && (w || wp || b)) printf("wheel %+d  wheel(pressed) %+d  button %d\n", w, wp, b);
    }
  }
  printf("%llu eye signals sent, %llu USB errors\n", (unsigned long long)n, (unsigned long long)errors);
  return errors ? 1 : 0;
}

// shader-fix <folder of a shader dump>: which shaders the layer's fix_shadows would correct
int ShaderFix(int argc, char** argv) {
  std::string dir;
  if (argc > 0) {
    dir = argv[0];
  } else {  // newest dump in ~/.cache/3dvision/shaders
    const char* x = getenv("XDG_CACHE_HOME");
    std::string base = (x && *x) ? std::string(x) + "/3dvision/shaders"
                                 : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.cache/3dvision/shaders";
    time_t best = 0;
    if (DIR* d = opendir(base.c_str())) {
      while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        std::string p = base + "/" + e->d_name;
        if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_mtime >= best) { best = st.st_mtime; dir = p; }
      }
      closedir(d);
    }
  }
  DIR* d = dir.empty() ? nullptr : opendir(dir.c_str());
  if (!d) {
    fprintf(stderr, "no shader dump (run the game with NV3D_DUMP_SHADERS=1)\n");
    return 1;
  }
  std::vector<std::string> names;
  while (dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n.size() > 7 && (n.compare(n.size() - 7, 7, ".fs.spv") == 0 || n.compare(n.size() - 7, 7, ".cs.spv") == 0))
      names.push_back(n);
  }
  closedir(d);
  std::sort(names.begin(), names.end());
  int fixed = 0;
  for (const std::string& n : names) {
    FILE* f = fopen((dir + "/" + n).c_str(), "rb");
    if (!f) continue;
    std::vector<uint32_t> code;
    uint32_t w;
    while (fread(&w, 4, 1, f) == 1) code.push_back(w);
    fclose(f);
    std::vector<uint32_t> out;
    std::string log;
    if (stereo3d::PatchScreenSpace(code.data(), code.size(), 0x100000ull, out, &log) == stereo3d::PatchResult::Patched) {
      printf("  %s  %s\n", n.c_str(), log.c_str());
      ++fixed;
    }
  }
  printf("%s: %zu fragment/compute shaders, %d would be corrected by fix_shadows\n", dir.c_str(), names.size(),
         fixed);
  return 0;
}

int main(int argc, char** argv) {
  Cfg().logLevel = 1;
  if (argc < 2) {
    printf("3dvision-tool - NVIDIA 3D Vision emitter helper\n\n"
           "  3dvision-tool extract-fw <nvstusb.sys | folder> [-o out.fw]\n"
           "  3dvision-tool status\n"
           "  3dvision-tool upload\n"
           "  3dvision-tool test [seconds=10] [hz=120] [repeat=1]   repeat 2: each eye twice (60 Hz alternation)\n"
           "  3dvision-tool shader-fix [shader dump folder]   which shaders fix_shadows corrects\n");
    return 2;
  }
  std::string cmd = argv[1];
  if (cmd == "extract-fw") return ExtractFw(argc - 2, argv + 2);
  if (cmd == "status") return Status();
  if (cmd == "upload") return Upload();
  if (cmd == "shader-fix") return ShaderFix(argc - 2, argv + 2);
  if (cmd == "test")
    return Test(argc > 2 ? atof(argv[2]) : 10.0, argc > 3 ? atof(argv[3]) : 120.0, argc > 4 ? atoi(argv[4]) : 1);
  fprintf(stderr, "unknown command %s\n", cmd.c_str());
  return 2;
}
