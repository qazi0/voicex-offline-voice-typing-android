package com.voicex.app.engine

import android.content.Context
import java.io.File

/**
 * JNI bridge to Qualcomm QNN HTP V68 (Hexagon 770 HMX NPU) running Parakeet-TDT-0.6B-v3.
 * Mel spectrogram and TDT greedy decoder/joiner run on CPU via ONNX Runtime; the 24-layer
 * FastConformer encoder runs 100% on the Hexagon V68 HMX tensor accelerator via precompiled
 * QNN EPContext binary (`encoder_v68_ctx.onnx` + `encoder_v68_ctx_qnn.bin`).
 */
object QnnParakeetNative {
  @Volatile private var loaded = false

  fun load() {
    if (loaded) return
    synchronized(this) {
      if (loaded) return
      System.loadLibrary("voicex_qnn_jni")
      loaded = true
    }
  }

  external fun nativeOpen(modelDir: String, libDir: String, nThreads: Int, errOut: Array<String?>): Long

  external fun nativeTranscribe(handle: Long, pcm: FloatArray, n: Int, timingsOut: FloatArray, errOut: Array<String?>): ByteArray?

  external fun nativeAbort(handle: Long)

  external fun nativeClose(handle: Long)
}

object QnnModelFiles {
  private val REQUIRED =
    listOf(
      "nemo128.onnx",
      "encoder_v68_ctx.onnx",
      "encoder_v68_ctx_qnn.bin",
      "decoder.int8.onnx",
      "joiner.int8.onnx",
      "tokens.txt",
    )

  fun internalDir(context: Context): File = File(context.filesDir, "qnn-v68")

  fun dir(context: Context): File? {
    val d = internalDir(context)
    return if (d.isDirectory && REQUIRED.all { File(d, it).let { f -> f.isFile && f.canRead() && f.length() > 0 } }) d else null
  }

  fun isPresent(context: Context): Boolean = dir(context) != null

  /** Pulls the precompiled Hexagon V68 bundle over USB adb-reverse loopback (127.0.0.1) into private app storage. */
  fun syncFromLocalhost(context: Context, port: Int): String {
    val dst = internalDir(context).apply { mkdirs() }
    val buf = ByteArray(1024 * 1024)
    for (name in REQUIRED) {
      val tmp = File(dst, "$name.part")
      val fin = File(dst, name)
      val conn = java.net.URL("http://127.0.0.1:$port/$name").openConnection() as java.net.HttpURLConnection
      conn.connectTimeout = 10_000
      conn.readTimeout = 60_000
      if (conn.responseCode != 200) throw IllegalStateException("HTTP ${conn.responseCode} for $name")
      conn.inputStream.use { input ->
        tmp.outputStream().use { output ->
          while (true) {
            val n = input.read(buf)
            if (n <= 0) break
            output.write(buf, 0, n)
          }
        }
      }
      if (!tmp.renameTo(fin)) throw IllegalStateException("rename failed for $name")
    }
    return dst.path
  }
}

object QnnWhisperNative {
  fun load() = QnnParakeetNative.load()

  external fun nativeOpen(modelDir: String, libDir: String, nThreads: Int, errOut: Array<String?>): Long

  external fun nativeTranscribe(handle: Long, pcm: FloatArray, n: Int, lang: String, timingsOut: FloatArray, errOut: Array<String?>): ByteArray?

  external fun nativeAbort(handle: Long)

  external fun nativeClose(handle: Long)
}

object QnnWhisperFiles {
  private val REQUIRED =
    listOf(
      "whisper_enc_v68_ctx.onnx",
      "whisper_enc_v68_ctx_qnn.bin",
      "turbo-decoder.int8.onnx",
      "whisper_mel_128.bin",
      "turbo-tokens.txt",
    )

  fun internalDir(context: Context): File = File(context.filesDir, "qnn-whisper-v68")

  fun dir(context: Context): File? {
    val d = internalDir(context)
    return if (d.isDirectory && REQUIRED.all { File(d, it).let { f -> f.isFile && f.canRead() && f.length() > 0 } }) d else null
  }

  fun isPresent(context: Context): Boolean = dir(context) != null

  fun syncFromLocalhost(context: Context, port: Int): String {
    val dst = internalDir(context).apply { mkdirs() }
    val buf = ByteArray(1024 * 1024)
    for (name in REQUIRED) {
      val tmp = File(dst, "$name.part")
      val fin = File(dst, name)
      val conn = java.net.URL("http://127.0.0.1:$port/$name").openConnection() as java.net.HttpURLConnection
      conn.connectTimeout = 10_000
      conn.readTimeout = 60_000
      if (conn.responseCode != 200) throw IllegalStateException("HTTP ${conn.responseCode} for $name")
      conn.inputStream.use { input ->
        tmp.outputStream().use { output ->
          while (true) {
            val n = input.read(buf)
            if (n <= 0) break
            output.write(buf, 0, n)
          }
        }
      }
      if (!tmp.renameTo(fin)) throw IllegalStateException("rename failed for $name")
    }
    return dst.path
  }
}
