#include <jni.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define QNN_WLOGI(...) __android_log_print(ANDROID_LOG_INFO, "VoiceX-QNN-Whisper", __VA_ARGS__)
#define QNN_WLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "VoiceX-QNN-Whisper", __VA_ARGS__)
#else
#define QNN_WLOGI(...) (std::fprintf(stderr, "[VoiceX-QNN-Whisper] " __VA_ARGS__), std::fputc('\n', stderr))
#define QNN_WLOGE(...) (std::fprintf(stderr, "[VoiceX-QNN-Whisper] " __VA_ARGS__), std::fputc('\n', stderr))
#endif

namespace {

constexpr size_t kMaxChunkSamples = 156800;  // 9.8s fits inside 1000-frame (10.0s) Whisper V68 bucket
constexpr size_t kMinChunkSamples = 120000;  // 7.5s earliest pause split point
constexpr size_t kEnergyWinSamples = 800;    // 50 ms window

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static std::string jstr(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r = c != nullptr ? c : "";
    if (c != nullptr) env->ReleaseStringUTFChars(s, c);
    return r;
}

static jbyteArray to_utf8_bytes(JNIEnv* env, const std::string& s) {
    jbyteArray out = env->NewByteArray(static_cast<jsize>(s.size()));
    if (out != nullptr && !s.empty()) {
        env->SetByteArrayRegion(out, 0, static_cast<jsize>(s.size()), reinterpret_cast<const jbyte*>(s.data()));
    }
    return out;
}

static std::string b64_decode(const std::string& in) {
    static const int T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::string out;
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        if (T[c] == -1) break;
        val = (val << 6) + T[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

static int64_t lang_code_to_token(const std::string& code) {
    // OpenAI Whisper tokenizer language token order (50259 = "en", 50260 = "zh", ...).
    static const char* kLangs[] = {
        "en","zh","de","es","ru","ko","fr","ja","pt","tr","pl","ca","nl","ar","sv","it","id","hi","fi","vi",
        "he","uk","el","ms","cs","ro","da","hu","ta","no","th","ur","hr","bg","lt","la","mi","ml","cy","sk",
        "te","fa","lv","bn","sr","az","sl","kn","et","mk","br","eu","is","hy","ne","mn","bs","kk","sq","sw",
        "gl","mr","pa","si","km","sn","yo","so","af","oc","ka","be","tg","sd","gu","am","yi","lo","uz","fo",
        "ht","ps","tk","nn","mt","sa","lb","my","bo","tl","mg","as","tt","haw","ln","ha","ba","jw","su","yue"
    };
    for (size_t i = 0; i < sizeof(kLangs) / sizeof(kLangs[0]); ++i) {
        if (code == kLangs[i]) return 50259 + static_cast<int64_t>(i);
    }
    return 50259;  // default English
}

struct QnnWhisperSession {
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> enc_sess;
    std::unique_ptr<Ort::Session> dec_sess;
    std::vector<float> mel_fb;
    std::unordered_map<int, std::string> tokens;
    std::string enc_in_name, enc_out0_name, enc_out1_name;
    std::vector<std::string> dec_in_names, dec_out_names;
    int n_frames = 1000;
    float load_ms = 0.0f;
    std::atomic<bool> abort{false};

    std::vector<float> hann, cos_tab, sin_tab;

    void init_fft_tables() {
        constexpr int N_FFT = 400;
        constexpr int N_FREQ = N_FFT / 2 + 1;
        constexpr float PI = 3.14159265358979323846f;
        hann.resize(N_FFT);
        for (int n = 0; n < N_FFT; ++n) hann[n] = 0.5f * (1.0f - std::cos(2.0f * PI * n / N_FFT));
        cos_tab.resize(N_FREQ * N_FFT);
        sin_tab.resize(N_FREQ * N_FFT);
        for (int k = 0; k < N_FREQ; ++k) {
            for (int n = 0; n < N_FFT; ++n) {
                float a = 2.0f * PI * k * n / N_FFT;
                cos_tab[k * N_FFT + n] = std::cos(a);
                sin_tab[k * N_FFT + n] = std::sin(a);
            }
        }
    }

    std::vector<float> compute_mel(const float* pcm_in, size_t n_samples) const {
        constexpr int N_FFT = 400;
        constexpr int HOP = 160;
        constexpr int N_FREQ = N_FFT / 2 + 1;
        constexpr int N_MELS = 128;

        int target = n_frames * HOP;
        std::vector<float> pcm(static_cast<size_t>(target), 0.0f);
        std::memcpy(pcm.data(), pcm_in, std::min<size_t>(n_samples, static_cast<size_t>(target)) * sizeof(float));

        int pad = N_FFT / 2;
        std::vector<float> padded(static_cast<size_t>(target + N_FFT), 0.0f);
        for (int i = 0; i < pad; ++i) padded[static_cast<size_t>(i)] = pcm[static_cast<size_t>(pad - i)];
        std::memcpy(padded.data() + pad, pcm.data(), static_cast<size_t>(target) * sizeof(float));
        for (int i = 0; i < pad; ++i) padded[static_cast<size_t>(pad + target + i)] = pcm[static_cast<size_t>(target - 2 - i)];

        std::vector<float> mel(static_cast<size_t>(N_MELS * n_frames), 0.0f);
        std::vector<float> frame(N_FFT), mag2(N_FREQ);
        float max_val = -1e30f;

        for (int t = 0; t < n_frames; ++t) {
            const float* src = padded.data() + t * HOP;
            for (int n = 0; n < N_FFT; ++n) frame[n] = src[n] * hann[n];
            for (int k = 0; k < N_FREQ; ++k) {
                const float* ct = cos_tab.data() + k * N_FFT;
                const float* st = sin_tab.data() + k * N_FFT;
                float re = 0.0f, im = 0.0f;
                for (int n = 0; n < N_FFT; ++n) {
                    re += frame[n] * ct[n];
                    im -= frame[n] * st[n];
                }
                mag2[k] = re * re + im * im;
            }
            for (int m = 0; m < N_MELS; ++m) {
                const float* fb = mel_fb.data() + m * N_FREQ;
                float s = 0.0f;
                for (int k = 0; k < N_FREQ; ++k) s += fb[k] * mag2[k];
                float v = std::log10(std::max(s, 1e-10f));
                mel[static_cast<size_t>(m * n_frames + t)] = v;
                if (v > max_val) max_val = v;
            }
        }
        float floor_val = max_val - 8.0f;
        for (float& v : mel) v = (std::max(v, floor_val) + 4.0f) * 0.25f;
        return mel;
    }

    std::string transcribe_chunk(const float* pcm, size_t n_samples, int64_t lang_tok, double& mel_ms, double& enc_ms, double& dec_ms) {
        if (n_samples == 0 || abort.load(std::memory_order_relaxed)) return {};
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

        double t0 = now_ms();
        auto mel = compute_mel(pcm, n_samples);
        mel_ms += now_ms() - t0;
        if (abort.load(std::memory_order_relaxed)) return {};

        double t1 = now_ms();
        int64_t mshape[3] = {1, 128, n_frames};
        Ort::Value mel_tensor = Ort::Value::CreateTensor<float>(mem, mel.data(), mel.size(), mshape, 3);
        const char* ein[] = {enc_in_name.c_str()};
        const char* eout[] = {enc_out0_name.c_str(), enc_out1_name.c_str()};
        auto enc_res = enc_sess->Run(Ort::RunOptions{nullptr}, ein, &mel_tensor, 1, eout, 2);
        enc_ms += now_ms() - t1;
        if (abort.load(std::memory_order_relaxed)) return {};

        double t2 = now_ms();
        std::vector<const char*> din_c, dout_c;
        for (auto& s : dec_in_names) din_c.push_back(s.c_str());
        for (auto& s : dec_out_names) dout_c.push_back(s.c_str());

        int64_t kv_shape[4] = {4, 1, 448, 1280};
        std::vector<float> self_k(4 * 448 * 1280, 0.0f), self_v(4 * 448 * 1280, 0.0f);
        auto ck_shape = enc_res[0].GetTensorTypeAndShapeInfo().GetShape();
        size_t ck_cnt = enc_res[0].GetTensorTypeAndShapeInfo().GetElementCount();
        std::vector<float> cross_k(ck_cnt), cross_v(ck_cnt);
        std::memcpy(cross_k.data(), enc_res[0].GetTensorData<float>(), ck_cnt * sizeof(float));
        std::memcpy(cross_v.data(), enc_res[1].GetTensorData<float>(), ck_cnt * sizeof(float));

        int64_t oshape[1] = {1};
        auto run_step = [&](int64_t* toks, int64_t ntoks, int64_t off) -> int64_t {
            int64_t ts[2] = {1, ntoks};
            std::vector<Ort::Value> ins;
            ins.push_back(Ort::Value::CreateTensor<int64_t>(mem, toks, static_cast<size_t>(ntoks), ts, 2));
            ins.push_back(Ort::Value::CreateTensor<float>(mem, self_k.data(), self_k.size(), kv_shape, 4));
            ins.push_back(Ort::Value::CreateTensor<float>(mem, self_v.data(), self_v.size(), kv_shape, 4));
            ins.push_back(Ort::Value::CreateTensor<float>(mem, cross_k.data(), cross_k.size(), ck_shape.data(), ck_shape.size()));
            ins.push_back(Ort::Value::CreateTensor<float>(mem, cross_v.data(), cross_v.size(), ck_shape.data(), ck_shape.size()));
            ins.push_back(Ort::Value::CreateTensor<int64_t>(mem, &off, 1, oshape, 1));
            auto outs = dec_sess->Run(Ort::RunOptions{nullptr}, din_c.data(), ins.data(), 6, dout_c.data(), 3);
            std::memcpy(self_k.data(), outs[1].GetTensorData<float>(), self_k.size() * sizeof(float));
            std::memcpy(self_v.data(), outs[2].GetTensorData<float>(), self_v.size() * sizeof(float));
            auto lshape = outs[0].GetTensorTypeAndShapeInfo().GetShape();
            int64_t vocab = lshape[2];
            const float* row = outs[0].GetTensorData<float>() + (ntoks - 1) * vocab;
            int64_t best = 0;
            for (int64_t i = 1; i < vocab; ++i) if (row[i] > row[best]) best = i;
            return best;
        };

        int64_t prompt[4] = {50258, lang_tok, 50360, 50364};
        int64_t next_tok = run_step(prompt, 4, 0);
        std::vector<int64_t> emitted;
        int64_t pos = 4;
        while (next_tok != 50257 && emitted.size() < 160 && !abort.load(std::memory_order_relaxed)) {
            if (next_tok < 50257) emitted.push_back(next_tok);
            next_tok = run_step(&next_tok, 1, pos++);
        }
        dec_ms += now_ms() - t2;

        std::string text;
        for (int64_t id : emitted) {
            auto it = tokens.find(static_cast<int>(id));
            if (it != tokens.end()) text += it->second;
        }
        // Trim leading/trailing whitespace
        size_t s = text.find_first_not_of(" \t\r\n");
        if (s == std::string::npos) return {};
        size_t e = text.find_last_not_of(" \t\r\n");
        return text.substr(s, e - s + 1);
    }

    static size_t find_split_point(const float* pcm, size_t start, size_t total) {
        size_t rem = total - start;
        if (rem <= kMaxChunkSamples) return total;
        size_t lo = start + kMinChunkSamples;
        size_t hi = std::min(total, start + kMaxChunkSamples);
        size_t best_pos = hi;
        double best_energy = 1e30;
        for (size_t pos = lo; pos + kEnergyWinSamples <= hi; pos += kEnergyWinSamples / 2) {
            double e = 0.0;
            for (size_t k = 0; k < kEnergyWinSamples; ++k) {
                double v = pcm[pos + k];
                e += v * v;
            }
            if (e < best_energy) {
                best_energy = e;
                best_pos = pos + kEnergyWinSamples / 2;
            }
        }
        return best_pos;
    }
};

static QnnWhisperSession* from_handle(jlong h) {
    return reinterpret_cast<QnnWhisperSession*>(static_cast<intptr_t>(h));
}

}  // namespace

#define QNN_WJNI(name) Java_com_voicex_app_engine_QnnWhisperNative_##name

extern "C" {

JNIEXPORT jlong JNICALL QNN_WJNI(nativeOpen)(JNIEnv* env, jobject, jstring jModelDir, jstring jLibDir, jint nThreads, jobjectArray jErrOut) {
    const std::string dir = jstr(env, jModelDir);
    const std::string lib_dir = jstr(env, jLibDir);
    try {
        double t0 = now_ms();
        auto s = std::make_unique<QnnWhisperSession>();
        s->init_fft_tables();
        s->mel_fb.resize(128 * 201);
        {
            std::ifstream f(dir + "/whisper_mel_128.bin", std::ios::binary);
            if (!f) throw std::runtime_error("whisper_mel_128.bin missing in " + dir);
            f.read(reinterpret_cast<char*>(s->mel_fb.data()), static_cast<std::streamsize>(s->mel_fb.size() * sizeof(float)));
        }
        {
            std::ifstream f(dir + "/turbo-tokens.txt");
            if (!f) throw std::runtime_error("turbo-tokens.txt missing in " + dir);
            std::string line;
            while (std::getline(f, line)) {
                auto sp = line.rfind(' ');
                if (sp == std::string::npos) continue;
                s->tokens[std::stoi(line.substr(sp + 1))] = b64_decode(line.substr(0, sp));
            }
        }
        if (s->tokens.empty()) throw std::runtime_error("turbo-tokens.txt empty");

        s->env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "voicex_qnn_whisper_v68");

        Ort::SessionOptions enc_opts;
        enc_opts.SetIntraOpNumThreads(nThreads > 0 ? nThreads : 4);
        enc_opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        std::unordered_map<std::string, std::string> qnn;
        qnn["backend_path"] = lib_dir.empty() ? "libQnnHtp.so" : (lib_dir + "/libQnnHtp.so");
        qnn["htp_performance_mode"] = "burst";
        qnn["enable_htp_fp16_precision"] = "0";
        qnn["qnn_context_priority"] = "high";
        enc_opts.AppendExecutionProvider("QNN", qnn);
        s->enc_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/whisper_enc_v68_ctx.onnx").c_str(), enc_opts);

        Ort::SessionOptions dec_opts;
        dec_opts.SetIntraOpNumThreads(nThreads > 0 ? nThreads : 4);
        dec_opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        s->dec_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/turbo-decoder.int8.onnx").c_str(), dec_opts);

        Ort::AllocatorWithDefaultOptions alloc;
        s->enc_in_name = s->enc_sess->GetInputNameAllocated(0, alloc).get();
        s->enc_out0_name = s->enc_sess->GetOutputNameAllocated(0, alloc).get();
        s->enc_out1_name = s->enc_sess->GetOutputNameAllocated(1, alloc).get();
        auto in_shape = s->enc_sess->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        if (in_shape.size() >= 3 && in_shape[2] > 0) s->n_frames = static_cast<int>(in_shape[2]);

        for (size_t i = 0; i < s->dec_sess->GetInputCount(); ++i) {
            s->dec_in_names.push_back(s->dec_sess->GetInputNameAllocated(i, alloc).get());
        }
        for (size_t i = 0; i < 3; ++i) {
            s->dec_out_names.push_back(s->dec_sess->GetOutputNameAllocated(i, alloc).get());
        }

        s->load_ms = static_cast<float>(now_ms() - t0);
        QNN_WLOGI("Opened Hexagon V68 QNN Whisper session in %.1f ms (n_frames=%d, vocab=%zu)",
                  s->load_ms, s->n_frames, s->tokens.size());
        return static_cast<jlong>(reinterpret_cast<intptr_t>(s.release()));
    } catch (const std::exception& e) {
        QNN_WLOGE("nativeOpen failed: %s", e.what());
        if (jErrOut != nullptr && env->GetArrayLength(jErrOut) >= 1) {
            env->SetObjectArrayElement(jErrOut, 0, env->NewStringUTF(e.what()));
        }
        return 0L;
    }
}

JNIEXPORT jbyteArray JNICALL QNN_WJNI(nativeTranscribe)(JNIEnv* env, jobject, jlong h, jfloatArray jPcm, jint n, jstring jLang, jfloatArray jTimingsOut, jobjectArray jErrOut) {
    auto* s = from_handle(h);
    if (s == nullptr || jPcm == nullptr || n <= 0) return nullptr;
    const jsize len = env->GetArrayLength(jPcm);
    if (n > len) return nullptr;

    std::vector<float> pcm(static_cast<size_t>(n));
    env->GetFloatArrayRegion(jPcm, 0, n, pcm.data());
    const int64_t lang_tok = lang_code_to_token(jstr(env, jLang));
    s->abort.store(false, std::memory_order_relaxed);

    try {
        double mel_ms = 0.0, enc_ms = 0.0, dec_ms = 0.0;
        std::string full_text;
        size_t pos = 0;
        while (pos < pcm.size() && !s->abort.load(std::memory_order_relaxed)) {
            size_t end = QnnWhisperSession::find_split_point(pcm.data(), pos, pcm.size());
            std::string part = s->transcribe_chunk(pcm.data() + pos, end - pos, lang_tok, mel_ms, enc_ms, dec_ms);
            if (!part.empty()) {
                if (!full_text.empty()) full_text.push_back(' ');
                full_text += part;
            }
            pos = end;
        }
        if (jTimingsOut != nullptr && env->GetArrayLength(jTimingsOut) >= 4) {
            float t[4] = {s->load_ms, static_cast<float>(mel_ms), static_cast<float>(enc_ms), static_cast<float>(dec_ms)};
            env->SetFloatArrayRegion(jTimingsOut, 0, 4, t);
        }
        if (s->abort.load(std::memory_order_relaxed)) {
            if (jErrOut != nullptr && env->GetArrayLength(jErrOut) >= 1) {
                env->SetObjectArrayElement(jErrOut, 0, env->NewStringUTF("ABORTED"));
            }
            return nullptr;
        }
        return to_utf8_bytes(env, full_text);
    } catch (const std::exception& e) {
        QNN_WLOGE("nativeTranscribe failed: %s", e.what());
        if (jErrOut != nullptr && env->GetArrayLength(jErrOut) >= 1) {
            env->SetObjectArrayElement(jErrOut, 0, env->NewStringUTF(e.what()));
        }
        return nullptr;
    }
}

JNIEXPORT void JNICALL QNN_WJNI(nativeAbort)(JNIEnv*, jobject, jlong h) {
    auto* s = from_handle(h);
    if (s != nullptr) s->abort.store(true, std::memory_order_relaxed);
}

JNIEXPORT void JNICALL QNN_WJNI(nativeClose)(JNIEnv*, jobject, jlong h) {
    auto* s = from_handle(h);
    delete s;
}

}  // extern "C"
