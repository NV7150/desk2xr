package com.k_root.desk2xr

import android.content.Context
import android.media.AudioAttributes
import android.media.SoundPool
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import androidx.xr.runtime.Session
import androidx.xr.scenecore.Entity
import androidx.xr.scenecore.PointSourceParams
import androidx.xr.scenecore.SpatialCapability
import androidx.xr.scenecore.SpatialSoundPool
import androidx.xr.scenecore.scene
import java.io.File
import java.io.FileOutputStream
import java.util.concurrent.Executors
import kotlin.math.PI
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin

/**
 * Spatial grab/release UI sound feedback for Full Space mode.
 *
 * Looks up the device's system UI grab/release WAV files at runtime without
 * bundling any system audio assets into the app. Because some system WAVs use
 * 24-bit PCM (which SoundPool may fail to decode cleanly), they are normalized
 * to 16-bit PCM in cacheDir when needed. If the system files are unavailable or
 * fail to load, crisp procedurally synthesized PCM earcons are used instead.
 */
internal class FullSpaceSoundFeedback {
    companion object {
        private const val TAG = "Desk2XR-FullSpaceSfx"

        private val GRAB_SYSTEM_PATHS = listOf(
            "/product/media/audio/ui/Grab.wav",
            "/system/media/audio/ui/Grab.wav",
            "/system_ext/media/audio/ui/Grab.wav",
        )
        private val RELEASE_SYSTEM_PATHS = listOf(
            "/product/media/audio/ui/Release.wav",
            "/system/media/audio/ui/Release.wav",
            "/system_ext/media/audio/ui/Release.wav",
        )

        private const val CACHE_GRAB_SYS16 = "desk2xr_sfx_grab_sys16.wav"
        private const val CACHE_RELEASE_SYS16 = "desk2xr_sfx_release_sys16.wav"
        private const val CACHE_GRAB_SYNTH = "desk2xr_sfx_grab_synth.wav"
        private const val CACHE_RELEASE_SYNTH = "desk2xr_sfx_release_synth.wav"

        private const val MAX_SYSTEM_WAV_BYTES = 524_288L
        private const val SYNTH_SAMPLE_RATE = 44_100
        private const val DEBOUNCE_MS = 85L
        private const val SYSTEM_VOLUME = 0.85f
        private const val SYNTH_VOLUME = 0.72f
    }

    private enum class Cue {
        GRAB,
        RELEASE,
    }

    private val lock = Any()
    private val executor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "Desk2XR-FullSpaceSfx").apply { isDaemon = true }
    }

    private var appContext: Context? = null
    private var soundPool: SoundPool? = null
    private var generation = 0

    private var grabSoundId = 0
    private var grabReady = false
    private var grabUsingSystem = false
    private var grabFallbackAttempted = false

    private var releaseSoundId = 0
    private var releaseReady = false
    private var releaseUsingSystem = false
    private var releaseFallbackAttempted = false

    private var lastGrabUptimeMs = 0L
    private var lastReleaseUptimeMs = 0L

    private val earlyLoadStatuses = HashMap<Int, Int>()

    fun prepare(context: Context) {
        val ctx = context.applicationContext
        val pool: SoundPool
        val gen: Int
        synchronized(lock) {
            appContext = ctx
            if (soundPool != null) return
            val attrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION)
                .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                .build()
            pool = SoundPool.Builder()
                .setMaxStreams(4)
                .setAudioAttributes(attrs)
                .build()
            soundPool = pool
            generation += 1
            gen = generation
            resetCueStatesLocked()
        }

        pool.setOnLoadCompleteListener { sp, sampleId, status ->
            onSampleLoadComplete(gen, sp, sampleId, status)
        }

        executor.execute {
            loadCue(ctx, pool, gen, Cue.GRAB)
            loadCue(ctx, pool, gen, Cue.RELEASE)
        }
    }

    fun playGrab(session: Session?, entity: Entity?) {
        playCue(Cue.GRAB, session, entity)
    }

    fun playRelease(session: Session?, entity: Entity?) {
        playCue(Cue.RELEASE, session, entity)
    }

    fun release() {
        val poolToRelease: SoundPool?
        synchronized(lock) {
            generation += 1
            poolToRelease = soundPool
            soundPool = null
            resetCueStatesLocked()
        }
        if (poolToRelease != null) {
            runCatching { poolToRelease.release() }
        }
    }

    private fun resetCueStatesLocked() {
        grabSoundId = 0
        grabReady = false
        grabUsingSystem = false
        grabFallbackAttempted = false
        releaseSoundId = 0
        releaseReady = false
        releaseUsingSystem = false
        releaseFallbackAttempted = false
        lastGrabUptimeMs = 0L
        lastReleaseUptimeMs = 0L
        earlyLoadStatuses.clear()
    }

    private fun isCurrentLocked(gen: Int, pool: SoundPool): Boolean =
        gen == generation && soundPool === pool

    private fun onSampleLoadComplete(gen: Int, sp: SoundPool, sampleId: Int, status: Int) {
        var triggerFallbackCue: Cue? = null
        var ctx: Context? = null
        synchronized(lock) {
            if (!isCurrentLocked(gen, sp)) return
            when (sampleId) {
                grabSoundId -> {
                    if (status == 0) {
                        grabReady = true
                        Log.i(TAG, "Grab SFX ready (system=$grabUsingSystem, sampleId=$sampleId)")
                    } else if (grabUsingSystem && !grabFallbackAttempted) {
                        grabFallbackAttempted = true
                        grabUsingSystem = false
                        triggerFallbackCue = Cue.GRAB
                        ctx = appContext
                    } else {
                        Log.w(TAG, "Grab SFX failed to load (system=$grabUsingSystem, status=$status)")
                    }
                }
                releaseSoundId -> {
                    if (status == 0) {
                        releaseReady = true
                        Log.i(TAG, "Release SFX ready (system=$releaseUsingSystem, sampleId=$sampleId)")
                    } else if (releaseUsingSystem && !releaseFallbackAttempted) {
                        releaseFallbackAttempted = true
                        releaseUsingSystem = false
                        triggerFallbackCue = Cue.RELEASE
                        ctx = appContext
                    } else {
                        Log.w(TAG, "Release SFX failed to load (system=$releaseUsingSystem, status=$status)")
                    }
                }
                else -> {
                    // Load completed before pool.load(...) returned its sampleId to the loader thread.
                    earlyLoadStatuses[sampleId] = status
                }
            }
        }
        val fallbackCue = triggerFallbackCue
        val fallbackCtx = ctx
        if (fallbackCue != null && fallbackCtx != null) {
            Log.w(TAG, "System $fallbackCue WAV decode failed (status=$status); falling back to synth")
            executor.execute { loadProceduralFallback(fallbackCtx, sp, gen, fallbackCue) }
        }
    }

    private fun loadCue(context: Context, pool: SoundPool, gen: Int, cue: Cue) {
        if (!synchronized(lock) { isCurrentLocked(gen, pool) }) return

        val sysCandidates = if (cue == Cue.GRAB) GRAB_SYSTEM_PATHS else RELEASE_SYSTEM_PATHS
        val sysCacheName = if (cue == Cue.GRAB) CACHE_GRAB_SYS16 else CACHE_RELEASE_SYS16
        val sysPath = runCatching {
            prepareSystemWavForSoundPool(context.cacheDir, sysCandidates, sysCacheName)
        }.onFailure { t ->
            Log.w(TAG, "Failed preparing system $cue WAV: ${t.message}")
        }.getOrNull()

        if (sysPath != null) {
            val loadedId = runCatching { pool.load(sysPath, 1) }.getOrDefault(0)
            if (loadedId != 0) {
                registerLoadedSample(gen, pool, cue, loadedId, usingSystem = true)
                return
            }
            Log.w(TAG, "SoundPool.load returned 0 for system $cue WAV ($sysPath)")
        }

        loadProceduralFallback(context, pool, gen, cue)
    }

    private fun loadProceduralFallback(context: Context, pool: SoundPool, gen: Int, cue: Cue) {
        if (!synchronized(lock) { isCurrentLocked(gen, pool) }) return

        val synthCacheName = if (cue == Cue.GRAB) CACHE_GRAB_SYNTH else CACHE_RELEASE_SYNTH
        val synthFile = File(context.cacheDir, synthCacheName)
        val ok = runCatching {
            writeProceduralWav(synthFile, cue)
            true
        }.onFailure { t ->
            Log.w(TAG, "Failed synthesizing $cue WAV: ${t.message}")
        }.getOrDefault(false)

        if (!ok || !synthFile.isFile) return
        val loadedId = runCatching { pool.load(synthFile.absolutePath, 1) }.getOrDefault(0)
        if (loadedId != 0) {
            registerLoadedSample(gen, pool, cue, loadedId, usingSystem = false)
        } else {
            Log.w(TAG, "SoundPool.load returned 0 for synthesized $cue WAV")
        }
    }

    private fun registerLoadedSample(
        gen: Int,
        pool: SoundPool,
        cue: Cue,
        sampleId: Int,
        usingSystem: Boolean,
    ) {
        var replayStatus: Int? = null
        synchronized(lock) {
            if (!isCurrentLocked(gen, pool)) return
            when (cue) {
                Cue.GRAB -> {
                    grabSoundId = sampleId
                    grabReady = false
                    grabUsingSystem = usingSystem
                    if (!usingSystem) grabFallbackAttempted = true
                }
                Cue.RELEASE -> {
                    releaseSoundId = sampleId
                    releaseReady = false
                    releaseUsingSystem = usingSystem
                    if (!usingSystem) releaseFallbackAttempted = true
                }
            }
            replayStatus = earlyLoadStatuses.remove(sampleId)
        }
        if (replayStatus != null) {
            onSampleLoadComplete(gen, pool, sampleId, replayStatus)
        }
    }

    private fun playCue(cue: Cue, session: Session?, entity: Entity?) {
        val ctx: Context
        val pool: SoundPool
        val soundId: Int
        val volume: Float
        val now = SystemClock.uptimeMillis()

        synchronized(lock) {
            val activePool = soundPool ?: return
            val activeCtx = appContext ?: return
            val ready = if (cue == Cue.GRAB) grabReady else releaseReady
            val id = if (cue == Cue.GRAB) grabSoundId else releaseSoundId
            if (!ready || id == 0) return

            val lastMs = if (cue == Cue.GRAB) lastGrabUptimeMs else lastReleaseUptimeMs
            if (now - lastMs < DEBOUNCE_MS) return
            if (cue == Cue.GRAB) {
                lastGrabUptimeMs = now
            } else {
                lastReleaseUptimeMs = now
            }

            val useSystem = if (cue == Cue.GRAB) grabUsingSystem else releaseUsingSystem
            ctx = activeCtx
            pool = activePool
            soundId = id
            volume = if (useSystem) SYSTEM_VOLUME else SYNTH_VOLUME
        }

        val soundEffectsEnabled = runCatching {
            Settings.System.getInt(ctx.contentResolver, Settings.System.SOUND_EFFECTS_ENABLED, 1) != 0
        }.getOrDefault(true)
        if (!soundEffectsEnabled) return

        if (session != null && entity != null && runCatching {
                session.scene.spatialCapabilities.contains(SpatialCapability.SPATIAL_AUDIO)
            }.getOrDefault(false)
        ) {
            val streamId = runCatching {
                SpatialSoundPool.play(
                    session,
                    pool,
                    soundId,
                    PointSourceParams(),
                    entity,
                    volume,
                    1,
                    0,
                    1.0f,
                )
            }.getOrDefault(SpatialSoundPool.PLAY_FAILED)
            if (streamId != SpatialSoundPool.PLAY_FAILED) return
        }

        runCatching {
            pool.play(soundId, volume, volume, 1, 0, 1.0f)
        }
    }

    private fun prepareSystemWavForSoundPool(
        cacheDir: File,
        candidates: List<String>,
        cacheFileName: String,
    ): String? {
        val source = candidates
            .asSequence()
            .map { File(it) }
            .firstOrNull { it.isFile && it.canRead() && it.length() in 45L..MAX_SYSTEM_WAV_BYTES }
            ?: return null

        val bytes = source.readBytes()
        if (bytes.size < 44) return null
        if (!matchAscii(bytes, 0, "RIFF") || !matchAscii(bytes, 8, "WAVE")) return null

        var audioFormat = -1
        var numChannels = -1
        var sampleRate = -1
        var bitsPerSample = -1
        var dataOffset = -1
        var dataSize = -1

        var pos = 12L
        val totalLen = bytes.size.toLong()
        while (pos + 8L <= totalLen) {
            val chunkOffset = pos.toInt()
            val chunkSize = readU32Le(bytes, chunkOffset + 4)
            val payloadStart = pos + 8L
            val payloadEnd = payloadStart + chunkSize
            if (chunkSize < 0L || payloadEnd > totalLen) break

            if (matchAscii(bytes, chunkOffset, "fmt ") && chunkSize >= 16L) {
                val p = payloadStart.toInt()
                audioFormat = readU16Le(bytes, p)
                numChannels = readU16Le(bytes, p + 2)
                sampleRate = readU32Le(bytes, p + 4).toInt()
                bitsPerSample = readU16Le(bytes, p + 14)
            } else if (matchAscii(bytes, chunkOffset, "data")) {
                dataOffset = payloadStart.toInt()
                dataSize = chunkSize.toInt()
            }

            pos = payloadEnd + (chunkSize and 1L)
        }

        if (numChannels !in 1..2 || sampleRate !in 8000..96000 || dataOffset < 0 || dataSize <= 0) {
            return null
        }
        if (audioFormat == 1 && bitsPerSample == 16) {
            return source.absolutePath
        }

        val bytesPerSample = when {
            audioFormat == 1 && bitsPerSample == 24 -> 3
            audioFormat == 1 && bitsPerSample == 32 -> 4
            audioFormat == 3 && bitsPerSample == 32 -> 4
            else -> return null
        }

        val blockAlign = numChannels * bytesPerSample
        val frameCount = dataSize / blockAlign
        if (frameCount <= 0) return null
        val sampleCount = frameCount * numChannels
        val outPcm = ByteArray(sampleCount * 2)

        var inIdx = dataOffset
        var outIdx = 0
        for (i in 0 until sampleCount) {
            val s16 = when {
                audioFormat == 1 && bitsPerSample == 24 -> {
                    val b0 = bytes[inIdx].toInt() and 0xFF
                    val b1 = bytes[inIdx + 1].toInt() and 0xFF
                    val b2 = bytes[inIdx + 2].toInt()
                    val s24 = b0 or (b1 shl 8) or (b2 shl 16)
                    ((s24 + 128) shr 8).coerceIn(-32768, 32767)
                }
                audioFormat == 1 && bitsPerSample == 32 -> {
                    val s32 = readI32Le(bytes, inIdx)
                    (s32 shr 16).coerceIn(-32768, 32767)
                }
                else -> {
                    val f = Float.fromBits(readI32Le(bytes, inIdx))
                    if (f.isFinite()) (f.coerceIn(-1f, 1f) * 32767f).roundToInt() else 0
                }
            }
            outPcm[outIdx] = (s16 and 0xFF).toByte()
            outPcm[outIdx + 1] = ((s16 ushr 8) and 0xFF).toByte()
            inIdx += bytesPerSample
            outIdx += 2
        }

        val outFile = File(cacheDir, cacheFileName)
        writePcm16Wav(outFile, numChannels, sampleRate, outPcm)
        return outFile.absolutePath
    }

    private fun writeProceduralWav(outFile: File, cue: Cue) {
        val sr = SYNTH_SAMPLE_RATE
        val durationSec = if (cue == Cue.GRAB) 0.085 else 0.095
        val frameCount = (sr * durationSec).roundToInt().coerceAtLeast(1)
        val pcm = ByteArray(frameCount * 2)

        val attackFrames = (sr * 0.0012).roundToInt().coerceAtLeast(1)
        val tailFadeFrames = (sr * 0.010).roundToInt().coerceAtLeast(1)

        var bodyPhase = 0.0
        var harmPhase = 0.0
        var tapPhase = 0.0

        val isGrab = (cue == Cue.GRAB)
        val peakGain = if (isGrab) 0.42 else 0.38
        val tapFreq = if (isGrab) 2700.0 else 2150.0
        val tapTau = if (isGrab) 0.0022 else 0.0024
        val tapMix = if (isGrab) 0.30 else 0.24

        val fStart = if (isGrab) 540.0 else 760.0
        val fEnd = if (isGrab) 900.0 else 450.0
        val sweepDur = if (isGrab) 0.016 else 0.020
        val bodyTau = if (isGrab) 0.013 else 0.015
        val harmTau = 0.007
        val harmMix = if (isGrab) 0.22 else 0.18

        for (i in 0 until frameCount) {
            val t = i.toDouble() / sr
            val sweepFrac = (t / sweepDur).coerceIn(0.0, 1.0)
            val bodyFreq = fStart * (fEnd / fStart).pow(sweepFrac)

            bodyPhase += (2.0 * PI * bodyFreq) / sr
            harmPhase += (2.0 * PI * bodyFreq * 2.02) / sr
            tapPhase += (2.0 * PI * tapFreq) / sr

            val body = sin(bodyPhase) * exp(-t / bodyTau)
            val harm = sin(harmPhase) * exp(-t / harmTau) * harmMix
            val tap = sin(tapPhase) * exp(-t / tapTau) * tapMix

            val attackEnv = if (i < attackFrames) {
                0.5 * (1.0 - cos(PI * i.toDouble() / attackFrames))
            } else {
                1.0
            }
            val remain = frameCount - 1 - i
            val tailEnv = if (remain < tailFadeFrames) {
                0.5 * (1.0 - cos(PI * remain.toDouble() / tailFadeFrames))
            } else {
                1.0
            }

            val sample = ((body + harm + tap) * attackEnv * tailEnv * peakGain).coerceIn(-1.0, 1.0)
            val s16 = (sample * 32767.0).roundToInt().coerceIn(-32768, 32767)
            val idx = i * 2
            pcm[idx] = (s16 and 0xFF).toByte()
            pcm[idx + 1] = ((s16 ushr 8) and 0xFF).toByte()
        }

        writePcm16Wav(outFile, numChannels = 1, sampleRate = sr, pcmBytes = pcm)
    }

    private fun writePcm16Wav(outFile: File, numChannels: Int, sampleRate: Int, pcmBytes: ByteArray) {
        val header = ByteArray(44)
        val byteRate = sampleRate * numChannels * 2
        val blockAlign = numChannels * 2
        val dataSize = pcmBytes.size
        val riffSize = 36 + dataSize

        writeAscii(header, 0, "RIFF")
        writeI32Le(header, 4, riffSize)
        writeAscii(header, 8, "WAVE")
        writeAscii(header, 12, "fmt ")
        writeI32Le(header, 16, 16)
        writeI16Le(header, 20, 1) // PCM
        writeI16Le(header, 22, numChannels)
        writeI32Le(header, 24, sampleRate)
        writeI32Le(header, 28, byteRate)
        writeI16Le(header, 32, blockAlign)
        writeI16Le(header, 34, 16)
        writeAscii(header, 36, "data")
        writeI32Le(header, 40, dataSize)

        FileOutputStream(outFile).use { fos ->
            fos.write(header)
            fos.write(pcmBytes)
        }
    }

    private fun matchAscii(bytes: ByteArray, offset: Int, tag: String): Boolean {
        if (offset < 0 || offset + tag.length > bytes.size) return false
        for (i in tag.indices) {
            if (bytes[offset + i].toInt().toChar() != tag[i]) return false
        }
        return true
    }

    private fun readU16Le(bytes: ByteArray, offset: Int): Int =
        (bytes[offset].toInt() and 0xFF) or ((bytes[offset + 1].toInt() and 0xFF) shl 8)

    private fun readI32Le(bytes: ByteArray, offset: Int): Int =
        (bytes[offset].toInt() and 0xFF) or
            ((bytes[offset + 1].toInt() and 0xFF) shl 8) or
            ((bytes[offset + 2].toInt() and 0xFF) shl 16) or
            ((bytes[offset + 3].toInt() and 0xFF) shl 24)

    private fun readU32Le(bytes: ByteArray, offset: Int): Long =
        readI32Le(bytes, offset).toLong() and 0xFFFFFFFFL

    private fun writeAscii(out: ByteArray, offset: Int, tag: String) {
        for (i in tag.indices) {
            out[offset + i] = tag[i].code.toByte()
        }
    }

    private fun writeI16Le(out: ByteArray, offset: Int, value: Int) {
        out[offset] = (value and 0xFF).toByte()
        out[offset + 1] = ((value ushr 8) and 0xFF).toByte()
    }

    private fun writeI32Le(out: ByteArray, offset: Int, value: Int) {
        out[offset] = (value and 0xFF).toByte()
        out[offset + 1] = ((value ushr 8) and 0xFF).toByte()
        out[offset + 2] = ((value ushr 16) and 0xFF).toByte()
        out[offset + 3] = ((value ushr 24) and 0xFF).toByte()
    }
}
