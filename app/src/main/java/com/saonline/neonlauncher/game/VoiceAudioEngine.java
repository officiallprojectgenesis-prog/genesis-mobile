package com.saonline.neonlauncher.game;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.util.Log;

import androidx.core.content.ContextCompat;

import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Android AudioTrack/AudioRecord backend for MTA Neon voice chat.
 * Playback uses one streaming mono 16-bit PCM AudioTrack per active speaker.
 * Capture runs on a background thread only while push-to-talk is active and
 * RECORD_AUDIO has been granted.
 */
final class VoiceAudioEngine {
    private static final String TAG = "WorldRPGNeon";
    private static final int MAX_PLAYBACK_TRACKS = 16;

    interface MicCallback {
        void onMicPcm(short[] samples, int count);
    }

    private final Context appContext;
    private final MicCallback micCallback;
    private final Object lock = new Object();
    private final LinkedHashMap<Integer, AudioTrack> playbackTracks =
            new LinkedHashMap<>(16, 0.75f, true);

    private boolean enabled = false;
    private int sampleRate = 16000;
    private volatile boolean capturing = false;
    private volatile AudioRecord activeRecorder = null;
    private Thread captureThread = null;

    VoiceAudioEngine(Context context, MicCallback callback) {
        this.appContext = context.getApplicationContext();
        this.micCallback = callback;
    }

    void configure(boolean isEnabled, int rateHz) {
        Thread prevThread;
        synchronized (lock) {
            final int resolvedRate = (rateHz == 8000 || rateHz == 16000 || rateHz == 32000) ? rateHz : 16000;
            if (enabled == isEnabled && sampleRate == resolvedRate) return;
            prevThread = stopCaptureLocked();
            releaseTracksLocked();
            enabled = isEnabled;
            sampleRate = resolvedRate;
        }
        joinQuietly(prevThread);
    }

    void writePlaybackPcm(int playerId, short[] pcm, int rateHz) {
        if (pcm == null || pcm.length == 0) return;
        synchronized (lock) {
            if (!enabled) return;
            final int rate = (rateHz == 8000 || rateHz == 16000 || rateHz == 32000) ? rateHz : sampleRate;
            AudioTrack track = playbackTracks.get(playerId);
            if (track == null || track.getSampleRate() != rate) {
                if (track != null) {
                    releaseTrackQuietly(track);
                    playbackTracks.remove(playerId);
                }
                while (playbackTracks.size() >= MAX_PLAYBACK_TRACKS) {
                    Iterator<Map.Entry<Integer, AudioTrack>> it = playbackTracks.entrySet().iterator();
                    if (!it.hasNext()) break;
                    Map.Entry<Integer, AudioTrack> oldest = it.next();
                    it.remove();
                    releaseTrackQuietly(oldest.getValue());
                }
                track = createTrack(rate);
                if (track == null) return;
                playbackTracks.put(playerId, track);
            }
            try {
                if (track.getPlayState() != AudioTrack.PLAYSTATE_PLAYING) {
                    track.play();
                }
                track.write(pcm, 0, pcm.length, AudioTrack.WRITE_NON_BLOCKING);
            } catch (RuntimeException e) {
                Log.w(TAG, "VoiceAudioEngine: playback write failed: " + e.getMessage());
            }
        }
    }

    boolean setCaptureActive(boolean active) {
        Thread prevThread = null;
        synchronized (lock) {
            if (!enabled || !active) {
                prevThread = stopCaptureLocked();
            } else if (capturing) {
                return true;
            }
        }
        if (prevThread != null) {
            joinQuietly(prevThread);
        }
        if (!active) return false;

        synchronized (lock) {
            if (!enabled) return false;
            if (capturing) return true;
            if (ContextCompat.checkSelfPermission(appContext, Manifest.permission.RECORD_AUDIO)
                    != PackageManager.PERMISSION_GRANTED) {
                Log.i(TAG, "VoiceAudioEngine: RECORD_AUDIO permission not granted");
                return false;
            }
            final int rate = sampleRate;
            final int frameSamples = Math.max(160, (rate * 20) / 1000);
            final int minBufBytes = AudioRecord.getMinBufferSize(
                    rate, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
            if (minBufBytes <= 0) {
                Log.w(TAG, "VoiceAudioEngine: invalid AudioRecord buffer size for rate " + rate);
                return false;
            }
            final int bufBytes = Math.max(minBufBytes, frameSamples * 8);
            AudioRecord candidate = null;
            final int[] sources = new int[] {
                    MediaRecorder.AudioSource.MIC,
                    MediaRecorder.AudioSource.VOICE_COMMUNICATION
            };
            for (int source : sources) {
                try {
                    AudioRecord r = new AudioRecord(
                            source,
                            rate,
                            AudioFormat.CHANNEL_IN_MONO,
                            AudioFormat.ENCODING_PCM_16BIT,
                            bufBytes);
                    if (r.getState() == AudioRecord.STATE_INITIALIZED) {
                        candidate = r;
                        break;
                    }
                    r.release();
                } catch (SecurityException | IllegalArgumentException e) {
                    Log.w(TAG, "VoiceAudioEngine: AudioRecord init failed (src=" + source + "): " + e.getMessage());
                }
            }
            if (candidate == null) {
                return false;
            }
            final AudioRecord recorder = candidate;
            capturing = true;
            activeRecorder = recorder;
            captureThread = new Thread(() -> runCaptureLoop(recorder, frameSamples * 5), "NeonVoiceCapture");
            captureThread.start();
            return true;
        }
    }

    void release() {
        Thread prevThread;
        synchronized (lock) {
            enabled = false;
            prevThread = stopCaptureLocked();
            releaseTracksLocked();
        }
        joinQuietly(prevThread);
    }

    private void runCaptureLoop(AudioRecord recorder, int chunkSamples) {
        final short[] buffer = new short[Math.max(160, chunkSamples)];
        try {
            recorder.startRecording();
            while (capturing && activeRecorder == recorder) {
                final int read = recorder.read(buffer, 0, buffer.length);
                if (read > 0 && micCallback != null) {
                    micCallback.onMicPcm(buffer, read);
                } else if (read < 0) {
                    break;
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "VoiceAudioEngine: capture loop error: " + e.getMessage());
        } finally {
            synchronized (lock) {
                if (activeRecorder == recorder) {
                    capturing = false;
                    activeRecorder = null;
                    captureThread = null;
                }
            }
            try {
                recorder.stop();
            } catch (RuntimeException ignored) {
            }
            try {
                recorder.release();
            } catch (RuntimeException ignored) {
            }
        }
    }

    private Thread stopCaptureLocked() {
        capturing = false;
        if (activeRecorder != null) {
            try {
                activeRecorder.stop();
            } catch (RuntimeException ignored) {
            }
            activeRecorder = null;
        }
        Thread prev = captureThread;
        captureThread = null;
        if (prev != null) {
            prev.interrupt();
        }
        return prev;
    }

    private static void joinQuietly(Thread thread) {
        if (thread == null || thread == Thread.currentThread()) return;
        try {
            thread.join(250);
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
    }

    private static void releaseTrackQuietly(AudioTrack track) {
        try {
            track.stop();
        } catch (RuntimeException ignored) {
        }
        try {
            track.release();
        } catch (RuntimeException ignored) {
        }
    }

    private void releaseTracksLocked() {
        for (AudioTrack track : playbackTracks.values()) {
            releaseTrackQuietly(track);
        }
        playbackTracks.clear();
    }

    private static AudioTrack createTrack(int rateHz) {
        final int minBytes = AudioTrack.getMinBufferSize(
                rateHz, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
        if (minBytes <= 0) return null;
        // 240ms streaming jitter buffer comfortably absorbs 100ms multi-frame desktop MTA packets.
        final int jitterBytes = Math.max(640, (rateHz * 240 / 1000) * 2);
        final int bufBytes = Math.max(minBytes, jitterBytes);
        try {
            AudioTrack track = new AudioTrack.Builder()
                    .setAudioAttributes(new AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_GAME)
                            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                            .build())
                    .setAudioFormat(new AudioFormat.Builder()
                            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                            .setSampleRate(rateHz)
                            .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                            .build())
                    .setBufferSizeInBytes(bufBytes)
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .build();
            if (track.getState() != AudioTrack.STATE_INITIALIZED) {
                track.release();
                return null;
            }
            return track;
        } catch (RuntimeException e) {
            Log.w(TAG, "VoiceAudioEngine: AudioTrack init failed: " + e.getMessage());
            return null;
        }
    }
}
