// Fuzz harness: the rnnoise_audio_eval tool (src/common/src/tools/audio_eval.cpp) through its own
// entry point, main(). The tool reads a dataset directory of WAV files; the fuzz input is written as
// the one clip of that dataset (the same bytes as the clean and the noisy recording), and the tool
// runs as
//   rnnoise_audio_eval --data-dir D --output-dir O --limit 1 --jobs 1 --sample-frames 200
// which parses the WAV with its hand-written RIFF chunk reader (readWavMono16), denoises it through
// RnNoiseCommonPlugin, computes the metrics and writes the processed WAVs into O.
//
// State kept across inputs: the scratch directories D and O under $TMPDIR, created once. Each input
// rewrites the only clip file, and the tool overwrites its outputs, so a run depends only on its input.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

// Rename the tool's main() so the harness can call it.
#define main rnnoise_audio_eval_main
#include "../src/common/src/tools/audio_eval.cpp"
#undef main

static std::string g_dataDir, g_outDir, g_clean, g_noisy;

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
    const char *tmp = std::getenv("TMPDIR");
    std::string tmpl = std::string(tmp && *tmp ? tmp : "/tmp") + "/audio_eval_fuzz.XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (mkdtemp(buf.data()) == nullptr) {
        std::perror("mkdtemp");
        std::abort();
    }
    const std::string root = buf.data();
    g_dataDir = root + "/data";
    g_outDir = root + "/out";
    mkdir(g_dataDir.c_str(), 0700);
    mkdir((g_dataDir + "/clean_testset_wav").c_str(), 0700);
    mkdir((g_dataDir + "/noisyreverb_testset_wav").c_str(), 0700);
    mkdir(g_outDir.c_str(), 0700);
    g_clean = g_dataDir + "/clean_testset_wav/clip.wav";
    g_noisy = g_dataDir + "/noisyreverb_testset_wav/clip.wav";
    return 0;
}

static bool writeFile(const std::string &path, const uint8_t *data, size_t size) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    const bool ok = std::fwrite(data, 1, size, f) == size;
    return std::fclose(f) == 0 && ok;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!writeFile(g_clean, data, size) || !writeFile(g_noisy, data, size)) {
        std::perror("write clip");
        std::abort();
    }
    std::string a0 = "rnnoise_audio_eval";
    std::string args[] = {"--data-dir", g_dataDir, "--output-dir", g_outDir, "--limit", "1",
                          "--jobs", "1", "--sample-frames", "200"};
    std::vector<char *> argv;
    argv.push_back(&a0[0]);
    for (std::string &s : args) argv.push_back(&s[0]);
    argv.push_back(nullptr);
    rnnoise_audio_eval_main(static_cast<int>(argv.size() - 1), argv.data());
    return 0;
}
