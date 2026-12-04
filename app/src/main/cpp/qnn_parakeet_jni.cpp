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
#define QNN_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "VoiceX-QNN", __VA_ARGS__)
#define QNN_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "VoiceX-QNN", __VA_ARGS__)
#define QNN_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "VoiceX-QNN", __VA_ARGS__)
#else
#define QNN_LOGI(...) (std::fprintf(stderr, "[VoiceX-QNN] " __VA_ARGS__), std::fputc('\n', stderr))
#define QNN_LOGW(...) (std::fprintf(stderr, "[VoiceX-QNN] " __VA_ARGS__), std::fputc('\n', stderr))
#define QNN_LOGE(...) (std::fprintf(stderr, "[VoiceX-QNN] " __VA_ARGS__), std::fputc('\n', stderr))
#endif

namespace {

constexpr int64_t kSampleRate = 16000;
// 9.8s safely fits inside the 1000-frame (10.0s) static Hexagon V68 encoder bucket.
constexpr size_t kMaxChunkSamples = 156800;
constexpr size_t kMinChunkSamples = 120000;  // 7.5s earliest pause split point
constexpr size_t kEnergyWinSamples = 800;    // 50 ms window for silence split search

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

static std::vector<std::string> load_tokens(const std::string& path) {
    std::ifstream f(path);
    std::vector<std::pair<int, std::string>> items;
    std::string line;
    int max_id = -1;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        auto sp = line.rfind(' ');
        if (sp == std::string::npos) continue;
        std::string tok = line.substr(0, sp);
        int id = std::stoi(line.substr(sp + 1));
        if (id > max_id) max_id = id;
        items.push_back({id, tok});
    }
    if (max_id < 0) return {};
    std::vector<std::string> out(static_cast<size_t>(max_id + 1));
    for (auto& kv : items) out[static_cast<size_t>(kv.first)] = kv.second;
    return out;
}

struct QnnParakeetSession {
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> mel_sess;
    std::unique_ptr<Ort::Session> enc_sess;
    std::unique_ptr<Ort::Session> dec_sess;
    std::unique_ptr<Ort::Session> join_sess;
    std::vector<std::string> tokens;
    std::string enc_in_name;
    std::string enc_out_name;
    int64_t max_len = 1000;
    int blank_id = 8192;
    float load_ms = 0.0f;
    std::atomic<bool> abort{false};

    std::string transcribe_chunk(const float* pcm, size_t n_samples, double& mel_ms, double& enc_ms, double& dec_ms) {
        if (n_samples == 0 || abort.load(std::memory_order_relaxed)) return {};
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

        // 1. Mel spectrogram (CPU, nemo128.onnx)
        double t0 = now_ms();
        int64_t wav_shape[2] = {1, static_cast<int64_t>(n_samples)};
        int64_t len_shape[1] = {1};
        int64_t wav_len = static_cast<int64_t>(n_samples);
        std::vector<float> wav_copy(pcm, pcm + n_samples);
        std::vector<Ort::Value> mel_in;
        mel_in.push_back(Ort::Value::CreateTensor<float>(mem, wav_copy.data(), wav_copy.size(), wav_shape, 2));
        mel_in.push_back(Ort::Value::CreateTensor<int64_t>(mem, &wav_len, 1, len_shape, 1));
        const char* mel_in_names[] = {"waveforms", "waveforms_lens"};
        const char* mel_out_names[] = {"features", "features_lens"};
        auto mel_out = mel_sess->Run(Ort::RunOptions{nullptr}, mel_in_names, mel_in.data(), 2, mel_out_names, 2);
        auto mel_shape = mel_out[0].GetTensorTypeAndShapeInfo().GetShape();
        int64_t t_mel_real = mel_out[1].GetTensorData<int64_t>()[0];
        const float* mel_ptr = mel_out[0].GetTensorData<float>();

        std::vector<float> padded_mel(static_cast<size_t>(128 * max_len), 0.0f);
        int64_t t_copy = std::min(mel_shape[2], max_len);
        for (int64_t f = 0; f < 128; ++f) {
            std::memcpy(&padded_mel[static_cast<size_t>(f * max_len)],
                        &mel_ptr[static_cast<size_t>(f * mel_shape[2])],
                        static_cast<size_t>(t_copy) * sizeof(float));
        }
        mel_ms += now_ms() - t0;
        if (abort.load(std::memory_order_relaxed)) return {};

        // 2. Encoder (Hexagon V68 HMX NPU via QNN HTP EPContext)
        double t1 = now_ms();
        int64_t enc_shape[3] = {1, 128, max_len};
        Ort::Value enc_in_tensor = Ort::Value::CreateTensor<float>(mem, padded_mel.data(), padded_mel.size(), enc_shape, 3);
        const char* ein[] = {enc_in_name.c_str()};
        const char* eout[] = {enc_out_name.c_str()};
        auto enc_res = enc_sess->Run(Ort::RunOptions{nullptr}, ein, &enc_in_tensor, 1, eout, 1);
        enc_ms += now_ms() - t1;
        if (abort.load(std::memory_order_relaxed)) return {};

        auto eo_shape = enc_res[0].GetTensorTypeAndShapeInfo().GetShape();
        const float* eo_data = enc_res[0].GetTensorData<float>();
        int64_t enc_dim = eo_shape[1];
        int64_t t_enc_total = eo_shape[2];
        int64_t t_enc_valid = std::min(t_enc_total, (t_mel_real + 7) / 8);

        // 3. TDT greedy decoder + joiner (CPU, INT8)
        double t2 = now_ms();
        std::vector<float> h(2 * 640, 0.0f), c(2 * 640, 0.0f), dec_out(640, 0.0f);
        const char* dec_in_names[] = {"targets", "target_length", "states.1", "onnx::Slice_3"};
        const char* dec_out_names[] = {"outputs", "prednet_lengths", "states", "162"};
        const char* join_in_names[] = {"encoder_outputs", "decoder_outputs"};
        const char* join_out_names[] = {"outputs"};

        auto run_dec = [&](int32_t tok) {
            int32_t tgt[1] = {tok};
            int32_t tlen[1] = {1};
            int64_t s11[2] = {1, 1}, s1[1] = {1}, sh[3] = {2, 1, 640};
            std::vector<Ort::Value> din;
            din.push_back(Ort::Value::CreateTensor<int32_t>(mem, tgt, 1, s11, 2));
            din.push_back(Ort::Value::CreateTensor<int32_t>(mem, tlen, 1, s1, 1));
            din.push_back(Ort::Value::CreateTensor<float>(mem, h.data(), h.size(), sh, 3));
            din.push_back(Ort::Value::CreateTensor<float>(mem, c.data(), c.size(), sh, 3));
            auto dout = dec_sess->Run(Ort::RunOptions{nullptr}, dec_in_names, din.data(), 4, dec_out_names, 4);
            std::memcpy(dec_out.data(), dout[0].GetTensorData<float>(), 640 * sizeof(float));
            std::memcpy(h.data(), dout[2].GetTensorData<float>(), h.size() * sizeof(float));
            std::memcpy(c.data(), dout[3].GetTensorData<float>(), c.size() * sizeof(float));
        };

        run_dec(blank_id);
        std::vector<int> emitted;
        std::vector<float> enc_t(static_cast<size_t>(enc_dim));
        int64_t se[3] = {1, enc_dim, 1}, sd[3] = {1, 640, 1};

        for (int64_t t = 0; t < t_enc_valid && !abort.load(std::memory_order_relaxed); ) {
            for (int64_t d = 0; d < enc_dim; ++d) {
                enc_t[static_cast<size_t>(d)] = eo_data[static_cast<size_t>(d * t_enc_total + t)];
            }
            int syms = 0;
            bool advanced = false;
            while (syms < 10) {
                std::vector<Ort::Value> jin;
                jin.push_back(Ort::Value::CreateTensor<float>(mem, enc_t.data(), enc_t.size(), se, 3));
                jin.push_back(Ort::Value::CreateTensor<float>(mem, dec_out.data(), dec_out.size(), sd, 3));
                auto jout = join_sess->Run(Ort::RunOptions{nullptr}, join_in_names, jin.data(), 2, join_out_names, 1);
                size_t jlen = jout[0].GetTensorTypeAndShapeInfo().GetElementCount();
                const float* logits = jout[0].GetTensorData<float>();

                int tok = 0;
                for (int i = 1; i <= blank_id; ++i) {
                    if (logits[i] > logits[tok]) tok = i;
                }
                int dur = 1;
                if (jlen > static_cast<size_t>(blank_id + 1)) {
                    int best_d = 0;
                    for (size_t i = 1; i < jlen - static_cast<size_t>(blank_id + 1); ++i) {
                        if (logits[blank_id + 1 + i] > logits[blank_id + 1 + best_d]) best_d = static_cast<int>(i);
                    }
                    dur = best_d;
                }
                if (tok != blank_id) {
                    emitted.push_back(tok);
                    run_dec(tok);
                    syms++;
                    if (dur > 0) {
                        t += dur;
                        advanced = true;
                        break;
                    }
                } else {
                    t += std::max(1, dur);
                    advanced = true;
                    break;
                }
            }
            if (!advanced) t += 1;
        }
        dec_ms += now_ms() - t2;

        std::string raw;
        for (int id : emitted) {
            if (id >= 0 && static_cast<size_t>(id) < tokens.size()) raw += tokens[static_cast<size_t>(id)];
        }
        std::string clean;
        for (size_t i = 0; i < raw.size(); ) {
            if (i + 2 < raw.size() &&
                static_cast<uint8_t>(raw[i]) == 0xE2 &&
                static_cast<uint8_t>(raw[i + 1]) == 0x96 &&
                static_cast<uint8_t>(raw[i + 2]) == 0x81) {
                if (!clean.empty()) clean.push_back(' ');
                i += 3;
            } else {
                clean.push_back(raw[i++]);
            }
        }
        return clean;
    }

    // Finds the lowest-energy 50 ms boundary inside [min_end, max_end] so long recordings split on natural pauses.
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

static QnnParakeetSession* from_handle(jlong h) {
    return reinterpret_cast<QnnParakeetSession*>(static_cast<intptr_t>(h));
}

}  // namespace

#define QNN_JNI(name) Java_com_voicex_app_engine_QnnParakeetNative_##name

extern "C" {

JNIEXPORT jlong JNICALL QNN_JNI(nativeOpen)(JNIEnv* env, jobject, jstring jModelDir, jstring jLibDir, jint nThreads, jobjectArray jErrOut) {
    const std::string dir = jstr(env, jModelDir);
    const std::string lib_dir = jstr(env, jLibDir);
    try {
        double t0 = now_ms();
        auto s = std::make_unique<QnnParakeetSession>();
        s->tokens = load_tokens(dir + "/tokens.txt");
        if (s->tokens.empty()) {
            throw std::runtime_error("tokens.txt missing or empty in " + dir);
        }
        s->blank_id = static_cast<int>(s->tokens.size()) - 1;
        s->env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "voicex_qnn_v68");

        Ort::SessionOptions cpu_opts;
        cpu_opts.SetIntraOpNumThreads(nThreads > 0 ? nThreads : 4);
        cpu_opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        s->mel_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/nemo128.onnx").c_str(), cpu_opts);
        s->dec_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/decoder.int8.onnx").c_str(), cpu_opts);
        s->join_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/joiner.int8.onnx").c_str(), cpu_opts);

        Ort::SessionOptions enc_opts;
        enc_opts.SetIntraOpNumThreads(nThreads > 0 ? nThreads : 4);
        enc_opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        std::unordered_map<std::string, std::string> qnn;
        qnn["backend_path"] = lib_dir.empty() ? "libQnnHtp.so" : (lib_dir + "/libQnnHtp.so");
        qnn["htp_performance_mode"] = "burst";
        qnn["enable_htp_fp16_precision"] = "0";
        qnn["htp_graph_finalization_optimization_mode"] = "3";
        qnn["qnn_context_priority"] = "high";
        enc_opts.AppendExecutionProvider("QNN", qnn);

        s->enc_sess = std::make_unique<Ort::Session>(*s->env, (dir + "/encoder_v68_ctx.onnx").c_str(), enc_opts);

        Ort::AllocatorWithDefaultOptions alloc;
        s->enc_in_name = s->enc_sess->GetInputNameAllocated(0, alloc).get();
        s->enc_out_name = s->enc_sess->GetOutputNameAllocated(0, alloc).get();
        auto in_shape = s->enc_sess->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        if (in_shape.size() >= 3 && in_shape[2] > 0) s->max_len = in_shape[2];

        s->load_ms = static_cast<float>(now_ms() - t0);
        QNN_LOGI("Opened Hexagon V68 QNN Parakeet session in %.1f ms (max_len=%lld, vocab=%zu)",
                 s->load_ms, static_cast<long long>(s->max_len), s->tokens.size());
        return static_cast<jlong>(reinterpret_cast<intptr_t>(s.release()));
    } catch (const std::exception& e) {
        QNN_LOGE("nativeOpen failed: %s", e.what());
        if (jErrOut != nullptr && env->GetArrayLength(jErrOut) >= 1) {
            env->SetObjectArrayElement(jErrOut, 0, env->NewStringUTF(e.what()));
        }
        return 0L;
    }
}

JNIEXPORT jbyteArray JNICALL QNN_JNI(nativeTranscribe)(JNIEnv* env, jobject, jlong h, jfloatArray jPcm, jint n, jfloatArray jTimingsOut, jobjectArray jErrOut) {
    auto* s = from_handle(h);
    if (s == nullptr || jPcm == nullptr || n <= 0) return nullptr;
    const jsize len = env->GetArrayLength(jPcm);
    if (n > len) return nullptr;

    std::vector<float> pcm(static_cast<size_t>(n));
    env->GetFloatArrayRegion(jPcm, 0, n, pcm.data());
    s->abort.store(false, std::memory_order_relaxed);

    try {
        double mel_ms = 0.0, enc_ms = 0.0, dec_ms = 0.0;
        std::string full_text;
        size_t pos = 0;
        while (pos < pcm.size() && !s->abort.load(std::memory_order_relaxed)) {
            size_t end = QnnParakeetSession::find_split_point(pcm.data(), pos, pcm.size());
            std::string part = s->transcribe_chunk(pcm.data() + pos, end - pos, mel_ms, enc_ms, dec_ms);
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
        QNN_LOGE("nativeTranscribe failed: %s", e.what());
        if (jErrOut != nullptr && env->GetArrayLength(jErrOut) >= 1) {
            env->SetObjectArrayElement(jErrOut, 0, env->NewStringUTF(e.what()));
        }
        return nullptr;
    }
}

JNIEXPORT void JNICALL QNN_JNI(nativeAbort)(JNIEnv*, jobject, jlong h) {
    auto* s = from_handle(h);
    if (s != nullptr) s->abort.store(true, std::memory_order_relaxed);
}

JNIEXPORT void JNICALL QNN_JNI(nativeClose)(JNIEnv*, jobject, jlong h) {
    auto* s = from_handle(h);
    delete s;
}

}  // extern "C"
