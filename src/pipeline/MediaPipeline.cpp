#include "pipeline/MediaPipeline.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <gst/app/gstappsrc.h>
#include <glib.h>
#include <tuple>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>
#include <atomic>

namespace airshow {

namespace {
// True if autoaudiosink can actually play: probes with a one-buffer audiotestsrc
// pipeline taken to PAUSED. Only success is remembered, so audio that appears
// later (HDMI plugged in, a slow sound server) is picked up by the next session. Machines without an audio stack (headless
// servers, CI runners) fail here; a failing sink would otherwise error whole
// pipelines, video included. AIRSHOW_NULL_AUDIO_SINK forces "no audio".
bool audioOutputUsable() {
    static std::atomic<bool> known{false};
    if (known) return true;
    const bool usable = [] {
        if (g_getenv("AIRSHOW_NULL_AUDIO_SINK")) return false;
        GstElement* p   = gst_pipeline_new("audio-probe");
        GstElement* src = gst_element_factory_make("audiotestsrc", nullptr);
        GstElement* snk = gst_element_factory_make("autoaudiosink", nullptr);
        if (!p || !src || !snk) {
            if (p) gst_object_unref(p);
            if (src) gst_object_unref(src);
            if (snk) gst_object_unref(snk);
            return false;
        }
        g_object_set(src, "num-buffers", 1, nullptr);
        gst_bin_add_many(GST_BIN(p), src, snk, nullptr);
        bool ok = gst_element_link(src, snk) &&
                  gst_element_set_state(p, GST_STATE_PAUSED) != GST_STATE_CHANGE_FAILURE;
        if (ok) {
            GstBus* bus = gst_element_get_bus(p);
            GstMessage* m = gst_bus_timed_pop_filtered(bus, 2 * GST_SECOND,
                GstMessageType(GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR));
            ok = m && GST_MESSAGE_TYPE(m) == GST_MESSAGE_ASYNC_DONE;
            if (m) gst_message_unref(m);
            gst_object_unref(bus);
        }
        gst_element_set_state(p, GST_STATE_NULL);
        gst_object_unref(p);
        return ok;
    }();
    if (usable) known = true;
    return usable;
}

// autoaudiosink, or a fakesink (with a one-time log line) when there is no usable
// audio output, so a machine without audio still shows video.
GstElement* makeAudioSink(const char* name) {
    if (audioOutputUsable()) return gst_element_factory_make("autoaudiosink", name);
    static std::once_flag once;
    std::call_once(once, [] {
        g_message("MediaPipeline: no usable audio output — audio will be discarded");
    });
    GstElement* fake = gst_element_factory_make("fakesink", name);
    if (fake) g_object_set(fake, "sync", FALSE, "async", FALSE, nullptr);
    return fake;
}
}  // namespace

// ── MediaPipeline ────────────────────────────────────────────────────────────

MediaPipeline::MediaPipeline() = default;

MediaPipeline::~MediaPipeline() {
    stop();
}

bool MediaPipeline::init(void* /*qmlVideoItem*/) {
    // D-05: Phase 1 uses videotestsrc + audiotestsrc to validate the pipeline.
    // D-06: Single shared pipeline — all future protocols converge on one pipeline.
    // Pipeline string concept:
    //   videotestsrc ! videoconvert ! appsink (→ VideoFrameCallback)
    //   audiotestsrc ! audioconvert ! autoaudiosink

    GstElement* pipeline     = gst_pipeline_new("airshow-pipeline");
    GstElement* videoSrc     = gst_element_factory_make("videotestsrc",  "videosrc");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "videoconvert");
    GstElement* videoSink    = createVideoSink("videosink", /*realtime=*/false);
    GstElement* audioSrc     = gst_element_factory_make("audiotestsrc",  "audiosrc");
    GstElement* audioConvert = gst_element_factory_make("audioconvert",  "audioconvert");
    GstElement* audioSink    = makeAudioSink("audiosink");

    if (!pipeline || !videoSrc || !videoConvert || !videoSink ||
        !audioSrc || !audioConvert || !audioSink) {
        g_warning("MediaPipeline::init — failed to create one or more GStreamer elements");
        if (pipeline)     gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (videoConvert) gst_object_unref(videoConvert);
        if (videoSink)    gst_object_unref(videoSink);
        if (audioSrc)     gst_object_unref(audioSrc);
        if (audioConvert) gst_object_unref(audioConvert);
        if (audioSink)    gst_object_unref(audioSink);
        return false;
    }

    gst_bin_add_many(GST_BIN(pipeline),
        videoSrc, videoConvert, videoSink,
        audioSrc, audioConvert, audioSink,
        nullptr);

    if (!gst_element_link_many(videoSrc, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::init — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }
    if (!gst_element_link_many(audioSrc, audioConvert, audioSink, nullptr)) {
        g_warning("MediaPipeline::init — failed to link audio branch");
        gst_object_unref(pipeline);
        return false;
    }

    m_pipeline  = pipeline;
    m_audioSink = audioSink;

    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::init — GST_STATE_CHANGE_FAILURE (PLAYING)");
        gst_object_unref(m_pipeline);
        m_pipeline  = nullptr;
        m_audioSink = nullptr;
        return false;
    }

    m_needsPlay = false;
    return true;
}

void MediaPipeline::play() {
    // Main appsrc/test pipeline
    if (m_pipeline) {
        GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
        if (ret == GST_STATE_CHANGE_FAILURE) {
            g_warning("MediaPipeline::play — GST_STATE_CHANGE_FAILURE on m_pipeline");
        }
        m_needsPlay = false;
    }
}

bool MediaPipeline::initDecoderPipeline() {
    // Per RESEARCH.md Pitfall 5: videotestsrc produces uncompressed video.
    // decodebin passes it through without adding a decoder element — the
    // element-added callback never fires for raw video.
    // Solution: videotestsrc ! x264enc ! decodebin ! videoconvert ! fakesink
    // This encodes to H.264 first, then decodes via decodebin, which WILL
    // trigger the decoder rank-based selection and fire element-added.
    //
    // x264enc lives in gstreamer1.0-plugins-ugly (Ubuntu) or plugins-bad.
    // If unavailable, log an error and apply software fallback directly (D-12).

    GstElement* pipeline     = gst_pipeline_new("decoder-detection-pipeline");
    GstElement* videoSrc     = gst_element_factory_make("videotestsrc",  "dec-videosrc");
    GstElement* encoder      = gst_element_factory_make("x264enc",       "dec-encoder");
    GstElement* decodebin    = gst_element_factory_make("decodebin",     "dec-decodebin");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "dec-videoconvert");
    GstElement* fakeSink     = gst_element_factory_make("fakesink",      "dec-fakesink");

    if (!pipeline || !videoSrc || !decodebin || !videoConvert || !fakeSink) {
        g_warning("initDecoderPipeline — failed to create core elements");
        if (pipeline)     gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (decodebin)    gst_object_unref(decodebin);
        if (videoConvert) gst_object_unref(videoConvert);
        if (fakeSink)     gst_object_unref(fakeSink);
        if (encoder)      gst_object_unref(encoder);
        return false;
    }

    if (!encoder) {
        // D-12: x264enc not installed — apply software fallback directly.
        g_warning("initDecoderPipeline — x264enc not available (install gstreamer1.0-plugins-ugly). "
                  "Decoder detection will report software fallback.");

        DecoderInfo fallback{"avdec_h264", DecoderType::Software};
        {
            std::lock_guard<std::mutex> lock(m_decoderMutex);
            m_activeDecoder = fallback;
        }
        g_warning("Software H.264 decoder selected: avdec_h264 (hardware unavailable)");
        if (m_decoderCallback) m_decoderCallback(fallback);

        gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (decodebin)    gst_object_unref(decodebin);
        if (videoConvert) gst_object_unref(videoConvert);
        if (fakeSink)     gst_object_unref(fakeSink);
        return true;  // D-12: Not a failure — software fallback is valid
    }

    // Connect the element-added signal BEFORE setting state.
    // MediaPipeline::onElementAdded is a static member — cast to GCallback is valid
    // and it receives `this` as the gpointer userdata, giving access to all private members.
    g_signal_connect(decodebin, "element-added",
                     G_CALLBACK(MediaPipeline::onElementAdded), this);

    gst_bin_add_many(GST_BIN(pipeline),
        videoSrc, encoder, decodebin, videoConvert, fakeSink, nullptr);

    // Link videotestsrc ! x264enc ! decodebin (decodebin pads are dynamic —
    // link up to decodebin; videoConvert and fakeSink are linked via pad-added signal)
    if (!gst_element_link_many(videoSrc, encoder, decodebin, nullptr)) {
        g_warning("initDecoderPipeline — failed to link src!encoder!decodebin");
        gst_object_unref(pipeline);
        return false;
    }

    // Handle dynamic src pad from decodebin.
    // g_signal_connect is a macro that takes exactly 4 arguments; the callback
    // must be a plain function pointer, not an inline lambda (the commas in the
    // lambda body confuse the preprocessor).  Use a named static helper instead.
    struct PadAddedHelper {
        static void callback(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
            auto* payload = static_cast<std::pair<GstElement*, GstElement*>*>(data);
            GstElement* convert  = payload->first;
            GstElement* fakesink = payload->second;

            GstPad* sinkPad = gst_element_get_static_pad(convert, "sink");
            if (!sinkPad || GST_PAD_IS_LINKED(sinkPad)) {
                if (sinkPad) gst_object_unref(sinkPad);
                return;
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("initDecoderPipeline — pad-added link failed");
            }
            gst_object_unref(sinkPad);
            gst_element_link(convert, fakesink);
        }
    };
    auto* padData = new std::pair<GstElement*, GstElement*>(videoConvert, fakeSink);
    g_signal_connect(decodebin, "pad-added", G_CALLBACK(PadAddedHelper::callback), padData);

    m_decoderPipeline = pipeline;

    GstStateChangeReturn ret = gst_element_set_state(m_decoderPipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("initDecoderPipeline — GST_STATE_CHANGE_FAILURE");
        gst_element_set_state(m_decoderPipeline, GST_STATE_NULL);
        gst_object_unref(m_decoderPipeline);
        m_decoderPipeline = nullptr;
        return false;
    }

    return true;
}

void MediaPipeline::setMuted(bool muted) {
    // D-08: Mute by setting volume to 0.0, not by disconnecting the audio branch.
    // This preserves A/V sync — critical per PITFALLS.md.
    m_muted = muted;
    if (m_audioSink) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(m_audioSink), "volume"))
            g_object_set(m_audioSink, "volume", muted ? 0.0 : 1.0, nullptr);
    }
    // Phase 5: Also mute the URI pipeline volume element if active
    if (m_uriVolume) {
        g_object_set(m_uriVolume, "volume", muted ? 0.0 : 1.0, nullptr);
    }
}

bool MediaPipeline::isMuted() const {
    return m_muted;
}

std::optional<DecoderInfo> MediaPipeline::activeDecoder() const {
    std::lock_guard<std::mutex> lock(m_decoderMutex);
    return m_activeDecoder;
}

void MediaPipeline::setDecoderSelectedCallback(DecoderSelectedCallback cb) {
    m_decoderCallback = std::move(cb);
}

void MediaPipeline::stop() {
    if (m_pipeline) {
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline    = nullptr;
        m_audioSink   = nullptr;
        m_videoAppsrc = nullptr;
        m_audioAppsrc = nullptr;
    }
    if (m_decoderPipeline) {
        gst_element_set_state(m_decoderPipeline, GST_STATE_NULL);
        gst_object_unref(m_decoderPipeline);
        m_decoderPipeline = nullptr;
    }
    // Phase 5: clean up URI pipeline
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
        gst_object_unref(m_uriPipeline);
        m_uriPipeline  = nullptr;
        m_uriDecodebin = nullptr;
        m_uriVolume    = nullptr;
    }
    stopCast();
    // Phase 8: clean up Miracast pipeline (and its bus watch)
    stopMiracast();
}

void MediaPipeline::setVideoFrameCallback(VideoFrameCallback cb)
{
    m_videoFrameCallback = std::move(cb);
}

// Static appsink new-sample callback — runs on GStreamer's streaming thread.
// Pulls the sample, maps the video frame, converts to QImage (RGBA), and
// invokes the registered VideoFrameCallback so the Qt item can render it.
GstFlowReturn MediaPipeline::onNewVideoSample(GstAppSink* sink, gpointer userData)
{
    auto* self = static_cast<MediaPipeline*>(userData);
    if (!self->m_videoFrameCallback) return GST_FLOW_OK;

    GstSample* sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_ERROR;

    GstBuffer* buf  = gst_sample_get_buffer(sample);
    GstCaps*   caps = gst_sample_get_caps(sample);

    GstVideoInfo info;
    if (caps && gst_video_info_from_caps(&info, caps)) {
        GstVideoFrame vframe;
        if (gst_video_frame_map(&vframe, &info, buf, GST_MAP_READ)) {
            const int    w      = GST_VIDEO_FRAME_WIDTH(&vframe);
            const int    h      = GST_VIDEO_FRAME_HEIGHT(&vframe);
            const int    stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
            const uchar* data   = static_cast<const uchar*>(
                                    GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));

            // RGBA in GStreamer memory maps directly to QImage::Format_RGBA8888.
            QImage frame(data, w, h, stride, QImage::Format_RGBA8888);
            QImage copy = frame.copy();  // Deep copy before unmapping GstBuffer.

            gst_video_frame_unmap(&vframe);
            self->m_videoFrameCallback(std::move(copy));
        }
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

GstElement* MediaPipeline::createVideoSink(const char* name, bool realtime)
{
    if (!m_videoFrameCallback) {
        // Headless (tests): same timing behaviour as the appsink below
        GstElement* fake = gst_element_factory_make("fakesink", name);
        if (fake && realtime) {
            g_object_set(fake, "sync", FALSE, "async", FALSE, nullptr);
        }
        return fake;
    }

    GstElement* sink = gst_element_factory_make("appsink", name);
    if (!sink) return nullptr;

    // Drop old frames when Qt is slow; RGBA maps directly onto QImage::Format_RGBA8888.
    GstCaps* caps = gst_caps_from_string("video/x-raw,format=RGBA");
    g_object_set(sink,
        "max-buffers", 2,
        "drop",        TRUE,
        "caps",        caps,
        nullptr);
    gst_caps_unref(caps);

    // async=FALSE is CRITICAL for live pipelines: without it, appsink returns
    // GST_STATE_CHANGE_ASYNC from PAUSED, blocking the pipeline in PAUSED forever
    // because a live branch can't complete preroll (e.g. audio decodebin with no caps yet).
    if (realtime) {
        g_object_set(sink, "sync", FALSE, "async", FALSE, nullptr);
    }

    // gst_app_sink_set_callbacks (not g_signal_connect) so the GstAppSink* signature
    // is enforced and the return value is handled.
    static GstAppSinkCallbacks appsinkCbs = {
        nullptr,                               // eos
        nullptr,                               // new_preroll
        MediaPipeline::onNewVideoSample,       // new_sample
        nullptr,                               // new_event (padding)
    };
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &appsinkCbs, this, nullptr);
    return sink;
}

// Drop buffered video and audio without replacing the shared appsrc objects.
void MediaPipeline::resetAppsrc() {
    if (!m_pipeline || !m_videoAppsrc) return;
    gst_element_set_state(m_pipeline, GST_STATE_READY);
    if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        g_warning("MediaPipeline: could not restart appsrc after disconnect");
}

bool MediaPipeline::initAppsrcPipeline(void* qmlVideoItem) {
    // Phase 4 appsrc-based pipeline for receiving live AirPlay A/V frames (D-03).
    //
    // Video branch:
    //   appsrc ! queue ! h264parse ! [vaapih264dec|avdec_h264] ! queue ! videoconvert
    //          ! video/x-raw,format=RGBA ! appsink
    //
    // Audio branch:
    //   appsrc ! queue ! decodebin ! audioconvert ! audioresample ! autoaudiosink
    //
    // Using appsink (not qml6glsink) avoids all GStreamer GL context sharing complexity
    // and the GL buffer pool deadlock that caused qml6glsink to stall after frame #1.
    // Decoded frames are delivered as RGBA QImages via m_videoFrameCallback, which
    // VideoFrameSink uses to render on Qt's scene graph thread — no shared GL state.
    //
    // queue elements are CRITICAL: without them, gst_app_src_push_buffer() blocks on the
    // UxPlay RAOP thread until the downstream sink releases the buffer, which requires the
    // Qt main thread. This cross-thread wait stalls after the first frame. Queues decouple
    // the producer (RAOP thread) from the consumer (decoder/renderer threads).

    GstElement* pipeline      = gst_pipeline_new("airshow-pipeline");
    GstElement* videoAppsrc   = gst_element_factory_make("appsrc",        "video_appsrc");
    GstElement* videoQueue    = gst_element_factory_make("queue",          "video_queue");
    GstElement* h264parse     = gst_element_factory_make("h264parse",      "h264parse");
    GstElement* decodeQueue   = gst_element_factory_make("queue",          "decode_queue");
    GstElement* videoConvert  = gst_element_factory_make("videoconvert",   "videoconvert");
    GstElement* audioAppsrc   = gst_element_factory_make("appsrc",         "audio_appsrc");
    GstElement* audioQueue    = gst_element_factory_make("queue",           "audio_queue");
    GstElement* audioDecode   = gst_element_factory_make("decodebin",      "audiodecode");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert",   "audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample",  "audioresample");
    GstElement* audioSink     = makeAudioSink("audiosink");

    // Configure queues for live screen mirroring — leaky=2 drops oldest when full so
    // we always display the latest frame rather than blocking the entire pipeline.
    // max-size-bytes=0 and max-size-time=0 disable byte/time limits; only buffer count limits.
    // videoQueue (encoded): hold a few encoded frames; drop oldest if decoder falls behind.
    // decodeQueue (decoded): decoded 1080p frames are ~3MB each — without leaky the queue
    //   fills after ~5 frames and permanently blocks avdec_h264. leaky=2 + max-buffers=2
    //   keeps only the 2 most recent decoded frames and drops older ones.
    if (videoQueue) {
        g_object_set(videoQueue,
            "max-size-buffers", 4,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest
            nullptr);
    }
    if (decodeQueue) {
        g_object_set(decodeQueue,
            "max-size-buffers", 2,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest
            nullptr);
    }

    // Video decoder: try hardware (vaapih264dec) first, fall back to avdec_h264 (D-12)
    GstElement* videoDecode = gst_element_factory_make("vaapih264dec", "videodecode");
    if (!videoDecode) {
        g_message("MediaPipeline::initAppsrcPipeline — vaapih264dec not available, falling back to avdec_h264");
        videoDecode = gst_element_factory_make("avdec_h264", "videodecode");
    }

    GstElement* videoSink = createVideoSink("videosink", /*realtime=*/true);

    // Verify all mandatory elements were created
    if (!pipeline || !videoAppsrc || !videoQueue || !h264parse || !decodeQueue ||
        !videoDecode || !videoConvert || !videoSink ||
        !audioAppsrc || !audioQueue || !audioDecode ||
        !audioConvert || !audioResample || !audioSink) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to create one or more GStreamer elements");
        if (pipeline)      gst_object_unref(pipeline);
        if (videoAppsrc)   gst_object_unref(videoAppsrc);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (h264parse)     gst_object_unref(h264parse);
        if (decodeQueue)   gst_object_unref(decodeQueue);
        if (videoDecode)   gst_object_unref(videoDecode);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        if (audioAppsrc)   gst_object_unref(audioAppsrc);
        if (audioQueue)    gst_object_unref(audioQueue);
        if (audioDecode)   gst_object_unref(audioDecode);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (audioSink)     gst_object_unref(audioSink);
        return false;
    }

    // Configure video appsrc for live screen mirroring:
    //   do-timestamp=TRUE — appsrc stamps each buffer with the pipeline running_time.
    //   is-live=TRUE      — never blocks; drops if downstream is slow.
    //   format=TIME       — PTS/DTS in nanoseconds.
    g_object_set(videoAppsrc,
        "stream-type",   0,
        "format",        GST_FORMAT_TIME,
        "is-live",       TRUE,
        "do-timestamp",  TRUE,
        nullptr);
    // UxPlay delivers one complete H.264 access unit per video_process callback.
    GstCaps* videoCaps = gst_caps_from_string(
        "video/x-h264,stream-format=byte-stream,alignment=au");
    g_object_set(videoAppsrc, "caps", videoCaps, nullptr);
    gst_caps_unref(videoCaps);

    // Configure audio appsrc: same live settings, caps set later via setAudioCaps()
    g_object_set(audioAppsrc,
        "stream-type",  0,
        "format",       GST_FORMAT_TIME,
        "is-live",      TRUE,
        "do-timestamp", TRUE,
        nullptr);

    // Add all elements to the pipeline
    gst_bin_add_many(GST_BIN(pipeline),
        videoAppsrc, videoQueue, h264parse, videoDecode, decodeQueue,
        videoConvert, videoSink,
        audioAppsrc, audioQueue, audioDecode, audioConvert, audioResample, audioSink,
        nullptr);

    // Video branch: appsrc ! videoQueue ! h264parse ! decoder ! decodeQueue ! videoconvert ! appsink
    if (!gst_element_link_many(videoAppsrc, videoQueue, h264parse, videoDecode,
                               decodeQueue, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Audio branch: appsrc ! queue ! decodebin (dynamic pads) -> audioconvert ! audioresample ! autoaudiosink
    // Link up to decodebin; the rest is connected via pad-added signal
    if (!gst_element_link_many(audioAppsrc, audioQueue, audioDecode, nullptr)) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to link audio appsrc to decodebin");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect decodebin pad-added signal to complete the audio chain dynamically
    struct AudioPadHelper {
        static void callback(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
            auto* payload = static_cast<std::tuple<GstElement*, GstElement*, GstElement*>*>(data);
            GstElement* convert  = std::get<0>(*payload);
            GstElement* resample = std::get<1>(*payload);
            GstElement* sink     = std::get<2>(*payload);

            // Only connect audio pads
            GstCaps* padCaps = gst_pad_get_current_caps(pad);
            if (!padCaps) padCaps = gst_pad_query_caps(pad, nullptr);
            if (padCaps) {
                const GstStructure* s = gst_caps_get_structure(padCaps, 0);
                const gchar* mediaType = gst_structure_get_name(s);
                if (!g_str_has_prefix(mediaType, "audio/")) {
                    gst_caps_unref(padCaps);
                    return;
                }
                gst_caps_unref(padCaps);
            }

            GstPad* sinkPad = gst_element_get_static_pad(convert, "sink");
            if (!sinkPad || GST_PAD_IS_LINKED(sinkPad)) {
                if (sinkPad) gst_object_unref(sinkPad);
                return;
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("MediaPipeline::initAppsrcPipeline — audio pad-added link failed");
            }
            gst_object_unref(sinkPad);
            gst_element_link_many(convert, resample, sink, nullptr);
        }
    };

    auto* audioPadData = new std::tuple<GstElement*, GstElement*, GstElement*>(
        audioConvert, audioResample, audioSink);
    g_signal_connect(audioDecode, "pad-added",
                     G_CALLBACK(AudioPadHelper::callback), audioPadData);


    // async=FALSE on audio sink child: autoaudiosink wraps pulsesink/alsasink which
    // returns ASYNC for PAUSED (opening audio device). Without this the pipeline
    // gets stuck in PAUSED forever when audio decodebin has no caps yet.
    // autoaudiosink itself has no "async" property — must set it on the child sink
    // via "element-added" signal, which fires when the real sink is created.
    if (GST_IS_BIN(audioSink)) g_signal_connect(audioSink, "element-added",
        G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
            g_object_set(child, "async", FALSE, "sync", FALSE, nullptr);
        }), nullptr);

    // decodebin async-handling=FALSE: prevents decodebin from propagating ASYNC
    // from its children, so the pipeline doesn't wait for format detection
    // before completing state transitions.
    g_object_set(audioDecode, "async-handling", FALSE, nullptr);

    m_pipeline    = pipeline;
    m_audioSink   = audioSink;
    m_videoAppsrc = videoAppsrc;
    m_audioAppsrc = audioAppsrc;

    // Start in PLAYING immediately — do-timestamp=TRUE on appsrc means the pipeline
    // clock is the timing source, so we need it running before the first buffer arrives.
    // (Previously held in PAUSED waiting for first frame; that approach broke because
    //  the clock wasn't running when we tried to timestamp frames.)
    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::initAppsrcPipeline — GST_STATE_CHANGE_FAILURE on PLAYING");
        gst_object_unref(m_pipeline);
        m_pipeline    = nullptr;
        m_audioSink   = nullptr;
        m_videoAppsrc = nullptr;
        m_audioAppsrc = nullptr;
        return false;
    }

    return true;
}

// ── Phase 5: URI-based pipeline (uridecodebin) ────────────────────────────────

bool MediaPipeline::initUriPipeline(void* /*qmlVideoItem*/, bool live) {
    // D-04, D-05: URI-based pipeline for DLNA media playback.
    // Pipeline: uridecodebin ! [video: videoconvert ! appsink (or fakesink)]
    //                          [audio: audioconvert ! audioresample ! volume ! autoaudiosink]
    // uridecodebin emits pad-added for each decoded stream — pads are connected
    // dynamically via the same pattern as initAppsrcPipeline.

    // Release any previous URI pipeline first. Senders such as VLC re-send LOAD
    // repeatedly; overwriting m_uriPipeline would leave the old one playing
    // (overlapping streams, doubled decode load).
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
        gst_object_unref(m_uriPipeline);
        m_uriPipeline  = nullptr;
        m_uriDecodebin = nullptr;
        m_uriVolume    = nullptr;
    }
    m_uriContext.reset();
    ++m_uriGeneration;

    GstElement* pipeline      = gst_pipeline_new("uri-pipeline");
    GstElement* uridecodebin  = gst_element_factory_make("uridecodebin",   "urisrc");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert",   "uri-audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample",  "uri-audioresample");
    GstElement* volume        = gst_element_factory_make("volume",         "uri-volume");
    GstElement* audioSink     = makeAudioSink("uri-audiosink");

    // Decoded video waiting for conversion. Not leaky, even when live: a sender
    // such as VLC streams faster than real time (it only slows when we stop
    // reading), so the decoder runs ahead of the clock; a leaky queue then keeps a
    // sparse set of far-future frames and the synced sink waits for each one
    // (measured: 9 frames in 25 s, vs 586 with a blocking queue). Back-pressure
    // instead paces the sender through TCP.
    GstElement* videoQueue   = gst_element_factory_make("queue",         "uri-videoqueue");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "uri-videoconvert");
    GstElement* videoSink    = createVideoSink("uri-videosink", /*realtime=*/live);
    if (live && videoQueue) {
        g_object_set(videoQueue,
            "max-size-buffers", 2,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            nullptr);
    }
    // The no-audio fallback must still run at the stream clock, or an audio-only
    // stream would race through to the end.
    if (audioSink && !GST_IS_BIN(audioSink)) {
        g_object_set(audioSink, "sync", TRUE, nullptr);
    }
    if (live && audioSink && GST_IS_BIN(audioSink)) {
        // Keep audio clock-synced (it paces the stream) but don't let it wait for
        // preroll: a live stream may have no audio, which would otherwise leave
        // the pipeline stuck in PAUSED.
        g_signal_connect(audioSink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "async")) {
                    g_object_set(child, "async", FALSE, nullptr);
                }
            }), nullptr);
    }
    if (live && videoSink && uridecodebin) {
        // Pace video to the stream clock instead of showing frames as they
        // arrive: a bursty sender (VLC) otherwise makes the picture race ahead of
        // the audio. Decode + conversion take longer than a frame (the software
        // decoder alone buffers several frames), so give the pipeline a latency
        // budget; with none, every frame is "late" at the sink. A realtime sender
        // that outruns us is caught up by dropping frames more than 500 ms late
        // (QoS off: upstream skipping is unpredictable); the 1 s decode buffer
        // bounds the rest.
        g_object_set(videoSink, "sync", TRUE, "async", FALSE,
                     "max-lateness", G_GINT64_CONSTANT(500000000), "qos", FALSE, nullptr);
        g_object_set(uridecodebin, "buffer-duration", G_GINT64_CONSTANT(1000000000), nullptr);
        gst_pipeline_set_latency(GST_PIPELINE(pipeline), 300 * GST_MSECOND);
    }

    if (!pipeline || !uridecodebin || !audioConvert || !audioResample || !volume || !audioSink ||
        !videoQueue || !videoConvert || !videoSink) {
        g_warning("MediaPipeline::initUriPipeline — failed to create one or more GStreamer elements");
        if (pipeline)      gst_object_unref(pipeline);
        if (uridecodebin)  gst_object_unref(uridecodebin);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (volume)        gst_object_unref(volume);
        if (audioSink)     gst_object_unref(audioSink);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        return false;
    }

    // Add all elements to pipeline — uridecodebin is not linked to sinks yet;
    // dynamic pads will be linked via pad-added callback
    gst_bin_add_many(GST_BIN(pipeline),
        uridecodebin, videoQueue, videoConvert, videoSink,
        audioConvert, audioResample, volume, audioSink,
        nullptr);

    // Pre-link the static parts of audio chain: audioconvert ! audioresample ! volume ! autoaudiosink
    // These are linked now; uridecodebin audio pad will link to audioconvert's sink in pad-added
    if (!gst_element_link_many(audioConvert, audioResample, volume, audioSink, nullptr)) {
        g_warning("MediaPipeline::initUriPipeline — failed to pre-link audio chain");
        gst_object_unref(pipeline);
        return false;
    }

    // Pre-link video chain: queue ! videoconvert ! videosink
    if (!gst_element_link_many(videoQueue, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::initUriPipeline — failed to pre-link video chain");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect pad-added signal on uridecodebin to link audio/video pads dynamically.
    // Payload carries the first elements of each branch's pre-linked chain.
    struct UriPadHelper {
        GstElement* videoIn;      // first element of the video chain
        GstElement* audioConvert;
    };
    auto* padData = new UriPadHelper{videoQueue, audioConvert};

    struct UriPadAddedCallback {
        static void callback(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
            auto* payload = static_cast<UriPadHelper*>(data);

            // Determine pad type from caps
            GstCaps* padCaps = gst_pad_get_current_caps(pad);
            if (!padCaps) padCaps = gst_pad_query_caps(pad, nullptr);
            if (!padCaps) return;

            const GstStructure* s = gst_caps_get_structure(padCaps, 0);
            const gchar* mediaType = gst_structure_get_name(s);
            gst_caps_unref(padCaps);

            if (g_str_has_prefix(mediaType, "video/")) {
                GstPad* sinkPad = gst_element_get_static_pad(payload->videoIn, "sink");
                if (sinkPad && !GST_PAD_IS_LINKED(sinkPad)) {
                    if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                        g_warning("MediaPipeline::initUriPipeline — video pad-added link failed");
                    }
                }
                if (sinkPad) gst_object_unref(sinkPad);
            } else if (g_str_has_prefix(mediaType, "audio/")) {
                GstPad* sinkPad = gst_element_get_static_pad(payload->audioConvert, "sink");
                if (sinkPad && !GST_PAD_IS_LINKED(sinkPad)) {
                    if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                        g_warning("MediaPipeline::initUriPipeline — audio pad-added link failed");
                    }
                }
                if (sinkPad) gst_object_unref(sinkPad);
            }
        }
    };

    g_signal_connect(uridecodebin, "pad-added",
                     G_CALLBACK(UriPadAddedCallback::callback), padData);

    // A sink that gets no data never prerolls, which holds the whole pipeline in
    // PAUSED: once the stream's pads are known, drop the sink of whichever kind
    // (audio or video) it doesn't have.
    struct UriSinks {
        GstElement* videoIn;
        GstElement* videoSink;
        GstElement* audioIn;
        GstElement* audioSink;
    };
    g_signal_connect_data(uridecodebin, "no-more-pads",
        G_CALLBACK(+[](GstElement* decodebin, gpointer data) {
            const auto* sinks = static_cast<UriSinks*>(data);
            GstObject* pipe = gst_element_get_parent(decodebin);
            if (!pipe) return;
            const auto dropIfUnused = [pipe](GstElement* in, GstElement* sink) {
                GstPad* pad = gst_element_get_static_pad(in, "sink");
                const bool used = pad && gst_pad_is_linked(pad);
                if (pad) gst_object_unref(pad);
                if (used) return;
                gst_element_set_locked_state(sink, TRUE);
                gst_element_set_state(sink, GST_STATE_NULL);
                gst_bin_remove(GST_BIN(pipe), sink);
            };
            dropIfUnused(sinks->videoIn, sinks->videoSink);
            dropIfUnused(sinks->audioIn, sinks->audioSink);
            gst_object_unref(pipe);
        }),
        new UriSinks{videoQueue, videoSink, audioConvert, audioSink},
        [](gpointer data, GClosure*) { delete static_cast<UriSinks*>(data); },
        GConnectFlags(0));

    // Watch the bus: log errors/warnings (unreachable URL, missing decoder, ...),
    // report the end of the stream, and apply the start position once the stream
    // has prerolled. Sync handler (see initMiracastPipeline for why not
    // gst_bus_add_watch).
    auto context = std::make_shared<UriContext>();
    context->pipeline = pipeline;
    if (GstBus* bus = gst_element_get_bus(pipeline)) {
        gst_bus_set_sync_handler(bus, &MediaPipeline::onUriBusMessage,
            new std::shared_ptr<UriContext>(context),
            [](gpointer data) { delete static_cast<std::shared_ptr<UriContext>*>(data); });
        gst_object_unref(bus);
    }
    m_uriContext = context;

    m_uriPipeline  = pipeline;
    m_uriDecodebin = uridecodebin;
    m_uriVolume    = volume;

    return true;
}

GstBusSyncReply MediaPipeline::onUriBusMessage(GstBus*, GstMessage* msg, gpointer data) {
    UriContext& ctx = **static_cast<std::shared_ptr<UriContext>*>(data);
    const GstMessageType t = GST_MESSAGE_TYPE(msg);

    if (t == GST_MESSAGE_ERROR || t == GST_MESSAGE_WARNING) {
        GError* err = nullptr;
        gchar*  dbg = nullptr;
        if (t == GST_MESSAGE_ERROR) gst_message_parse_error(msg, &err, &dbg);
        else                        gst_message_parse_warning(msg, &err, &dbg);
        g_warning("URI pipeline %s from %s: %s (%s)",
                  t == GST_MESSAGE_ERROR ? "error" : "warning",
                  GST_OBJECT_NAME(msg->src), err ? err->message : "?", dbg ? dbg : "");
        if (err) g_error_free(err);
        g_free(dbg);
    }

    if ((t == GST_MESSAGE_ERROR || t == GST_MESSAGE_EOS) &&
        !ctx.ended.exchange(true) && ctx.onEnded) {
        ctx.onEnded(t == GST_MESSAGE_ERROR);
    }

    if (t == GST_MESSAGE_ASYNC_DONE && GST_MESSAGE_SRC(msg) == GST_OBJECT(ctx.pipeline) &&
        ctx.startPosition > 0 && !ctx.startHandled.exchange(true)) {
        // Seeking from the bus handler would deadlock: do it on another thread.
        gst_element_call_async(ctx.pipeline,
            [](GstElement* element, gpointer user) {
                UriContext& c = **static_cast<std::shared_ptr<UriContext>*>(user);
                GstQuery* query = gst_query_new_seeking(GST_FORMAT_TIME);
                gboolean seekable = FALSE;
                if (gst_element_query(element, query))
                    gst_query_parse_seeking(query, nullptr, &seekable, nullptr, nullptr);
                gst_query_unref(query);
                // A stream that can't seek (a transcode over HTTP) already
                // begins at the requested position.
                if (seekable && gst_element_seek_simple(element, GST_FORMAT_TIME,
                        GstSeekFlags(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                        c.startPosition)) {
                    c.seeked = true;
                }
            },
            new std::shared_ptr<UriContext>(*static_cast<std::shared_ptr<UriContext>*>(data)),
            [](gpointer user) { delete static_cast<std::shared_ptr<UriContext>*>(user); });
    }
    return GST_BUS_DROP;
}

void MediaPipeline::setUriStartPosition(gint64 positionNs) {
    if (m_uriContext) m_uriContext->startPosition = positionNs;
}

void MediaPipeline::setUriEndedCallback(std::function<void(bool)> onEnded) {
    if (m_uriContext) m_uriContext->onEnded = std::move(onEnded);
}

bool MediaPipeline::uriStartSeeked() const {
    return m_uriContext && m_uriContext->seeked;
}

void MediaPipeline::setUri(const std::string& uri) {
    if (!m_uriPipeline || !m_uriDecodebin) {
        g_warning("MediaPipeline::setUri — URI pipeline not initialized");
        return;
    }
    // Stop to NULL before changing URI (Pitfall 4 from RESEARCH.md)
    gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
    g_object_set(m_uriDecodebin, "uri", uri.c_str(), nullptr);
    // PAUSED prerolls the pipeline (buffers, but does not play)
    gst_element_set_state(m_uriPipeline, GST_STATE_PAUSED);
}

void MediaPipeline::playUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_PLAYING);
    }
}

void MediaPipeline::pauseUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_PAUSED);
    }
}

void MediaPipeline::stopUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
    }
}

gint64 MediaPipeline::queryPosition() const {
    if (!m_uriPipeline) return -1;
    gint64 pos = -1;
    gst_element_query_position(m_uriPipeline, GST_FORMAT_TIME, &pos);
    return pos;
}

gint64 MediaPipeline::queryDuration() const {
    if (!m_uriPipeline) return -1;
    gint64 dur = -1;
    gst_element_query_duration(m_uriPipeline, GST_FORMAT_TIME, &dur);
    return dur;
}

void MediaPipeline::seekUri(gint64 positionNs) {
    if (!m_uriPipeline) return;
    gst_element_seek_simple(m_uriPipeline, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
        positionNs);
}

void MediaPipeline::setVolume(double volume) {
    if (m_uriVolume) {
        g_object_set(m_uriVolume, "volume", volume, nullptr);
    }
    // Also set on appsrc pipeline audio sink if active (for consistency)
    if (m_audioSink) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(m_audioSink), "volume"))
            g_object_set(m_audioSink, "volume", volume, nullptr);
    }
}

double MediaPipeline::getVolume() const {
    if (m_uriVolume) {
        gdouble vol = 1.0;
        g_object_get(m_uriVolume, "volume", &vol, nullptr);
        return static_cast<double>(vol);
    }
    return 1.0;
}

void MediaPipeline::setAudioCaps(const char* capsString) {
    if (!m_audioAppsrc || !capsString) return;
    GstCaps* caps = gst_caps_from_string(capsString);
    if (!caps) {
        g_warning("MediaPipeline::setAudioCaps — invalid caps string: %s", capsString);
        return;
    }
    g_object_set(m_audioAppsrc, "caps", caps, nullptr);
    gst_caps_unref(caps);
}

// ── onElementAdded — static member (used by Plan 03 decoder detection) ───────
// Defined here; connected via g_signal_connect in initDecoderPipeline() (Plan 03).
// As a static member it has the same linkage as a free function but no friend
// declaration is needed — private member access goes through the userData cast.
void MediaPipeline::onElementAdded(GstBin* /*bin*/, GstElement* element, gpointer userData) {
    auto* self = static_cast<MediaPipeline*>(userData);
    if (!self) return;

    GstElementFactory* factory = gst_element_get_factory(element);
    if (!factory) return;

    const gchar* name  = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
    const gchar* klass = gst_element_factory_get_klass(factory);

    if (!name || !klass) return;

    // Only care about video decoders
    if (g_strstr_len(klass, -1, "Decoder/Video") == nullptr) return;

    const bool isHardware =
        g_str_has_prefix(name, "vaapi")    ||  // Linux VAAPI (D-11)
        g_str_has_prefix(name, "vah")      ||  // Linux va plugin (vah264dec)
        g_str_has_prefix(name, "nv")       ||  // NVIDIA NVDEC (D-11)
        g_str_has_prefix(name, "vtdec")    ||  // macOS VideoToolbox (D-11)
        g_str_has_prefix(name, "d3d11")    ||  // Windows D3D11 (D-11)
        g_str_has_prefix(name, "mfh264dec");   // Windows Media Foundation (D-11)

    DecoderInfo info{name, isHardware ? DecoderType::Hardware : DecoderType::Software};

    if (isHardware) {
        g_info("Hardware H.264 decoder selected: %s", name);
    } else {
        // D-12: Log a warning but do not crash or refuse to play
        g_warning("Software H.264 decoder selected: %s (hardware unavailable)", name);
    }

    {
        std::lock_guard<std::mutex> lock(self->m_decoderMutex);
        self->m_activeDecoder = info;
    }
    if (self->m_decoderCallback) {
        self->m_decoderCallback(info);
    }
}

void MediaPipeline::setQmlVideoItem(void* item) {
    m_qmlVideoItem = item;
    g_message("MediaPipeline: QML video item stored for deferred pipeline creation");
}

// ── Google Cast Streaming playback ────────────────────────────────────────────
//
// CastStreamingReceiver handles the network side (RTP, AES-CTR, frame assembly,
// RTCP feedback) and hands over complete encoded frames. This pipeline only decodes
// and renders them:
//   appsrc(video caps) ! queue ! decodebin ~> queue ! videoconvert ! appsink
//   appsrc(audio caps) ! queue ! decodebin ~> audioconvert ! audioresample ! autoaudiosink

namespace {

// decodebin pad-added: link pads of the given media type ("video/" or "audio/")
// to the first element of the pre-linked downstream chain.
struct DecodebinLink {
    const char* mediaPrefix;
    GstElement* target;

    static void onPadAdded(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
        auto* self = static_cast<DecodebinLink*>(data);
        GstCaps* caps = gst_pad_get_current_caps(pad);
        if (!caps) caps = gst_pad_query_caps(pad, nullptr);
        if (!caps) return;
        const bool matches = g_str_has_prefix(
            gst_structure_get_name(gst_caps_get_structure(caps, 0)), self->mediaPrefix);
        gst_caps_unref(caps);
        if (!matches) return;

        GstPad* sinkPad = gst_element_get_static_pad(self->target, "sink");
        if (sinkPad && !GST_PAD_IS_LINKED(sinkPad) &&
            gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
            g_warning("MediaPipeline: Cast %s decodebin pad link failed", self->mediaPrefix);
        }
        if (sinkPad) gst_object_unref(sinkPad);
    }

    static void free(gpointer data, GClosure*) { delete static_cast<DecodebinLink*>(data); }
};

GstElement* makeLiveAppsrc(const char* name, const std::string& caps) {
    GstElement* src = gst_element_factory_make("appsrc", name);
    if (!src) return nullptr;
    GstCaps* c = gst_caps_from_string(caps.c_str());
    g_object_set(src,
        "stream-type",  0,
        "format",       GST_FORMAT_TIME,
        "is-live",      TRUE,
        "do-timestamp", TRUE,
        "caps",         c,
        nullptr);
    gst_caps_unref(c);
    return src;
}

GstElement* makeLeakyQueue(const char* name, guint maxBuffers) {
    GstElement* q = gst_element_factory_make("queue", name);
    if (q) {
        g_object_set(q,
            "max-size-buffers", maxBuffers,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest — always show the latest frame
            nullptr);
    }
    return q;
}

} // namespace

bool MediaPipeline::initCastPipeline(const std::string& videoCaps, const std::string& audioCaps) {
    stopCast();
    if (videoCaps.empty() && audioCaps.empty()) return false;

    GstElement* pipeline = gst_pipeline_new("cast-pipeline");
    if (!pipeline) return false;

    auto fail = [pipeline](const char* what) {
        g_warning("MediaPipeline::initCastPipeline — %s", what);
        gst_object_unref(pipeline);
        return false;
    };

    GstElement* videoSrc = nullptr;
    if (!videoCaps.empty()) {
        videoSrc                 = makeLiveAppsrc("cast-video-src", videoCaps);
        GstElement* inQueue      = makeLeakyQueue("cast-video-queue", 8);
        GstElement* decode       = gst_element_factory_make("decodebin", "cast-video-decode");
        GstElement* outQueue     = makeLeakyQueue("cast-video-outqueue", 2);
        GstElement* convert      = gst_element_factory_make("videoconvert", "cast-videoconvert");
        GstElement* sink         = createVideoSink("cast-videosink", /*realtime=*/true);
        if (!videoSrc || !inQueue || !decode || !outQueue || !convert || !sink) {
            for (GstElement* e : {videoSrc, inQueue, decode, outQueue, convert, sink})
                if (e) gst_object_unref(e);
            return fail("failed to create video elements");
        }
        gst_bin_add_many(GST_BIN(pipeline), videoSrc, inQueue, decode, outQueue, convert, sink, nullptr);
        if (!gst_element_link_many(videoSrc, inQueue, decode, nullptr) ||
            !gst_element_link_many(outQueue, convert, sink, nullptr)) {
            return fail("failed to link video branch");
        }
        g_object_set(decode, "async-handling", FALSE, nullptr);
        g_signal_connect_data(decode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                              new DecodebinLink{"video/", outQueue}, DecodebinLink::free,
                              GConnectFlags(0));
    }

    GstElement* audioSrc = nullptr;
    if (!audioCaps.empty()) {
        audioSrc             = makeLiveAppsrc("cast-audio-src", audioCaps);
        GstElement* queue    = makeLeakyQueue("cast-audio-queue", 16);
        GstElement* decode   = gst_element_factory_make("decodebin", "cast-audio-decode");
        GstElement* convert  = gst_element_factory_make("audioconvert", "cast-audioconvert");
        GstElement* resample = gst_element_factory_make("audioresample", "cast-audioresample");
        GstElement* sink     = makeAudioSink("cast-audiosink");
        if (!audioSrc || !queue || !decode || !convert || !resample || !sink) {
            for (GstElement* e : {audioSrc, queue, decode, convert, resample, sink})
                if (e) gst_object_unref(e);
            return fail("failed to create audio elements");
        }
        gst_bin_add_many(GST_BIN(pipeline), audioSrc, queue, decode, convert, resample, sink, nullptr);
        if (!gst_element_link_many(audioSrc, queue, decode, nullptr) ||
            !gst_element_link_many(convert, resample, sink, nullptr)) {
            return fail("failed to link audio branch");
        }
        g_object_set(decode, "async-handling", FALSE, nullptr);
        g_signal_connect_data(decode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                              new DecodebinLink{"audio/", convert}, DecodebinLink::free,
                              GConnectFlags(0));
        // Same as the AirPlay pipeline: the real audio sink inside autoaudiosink must not
        // wait for preroll, or the live pipeline stalls in PAUSED.
        if (GST_IS_BIN(sink)) g_signal_connect(sink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "async"))
                    g_object_set(child, "async", FALSE, "sync", FALSE, nullptr);
            }), nullptr);
        m_castAudioSink = sink;
    }

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        m_castAudioSink = nullptr;
        return fail("GST_STATE_CHANGE_FAILURE on PLAYING");
    }

    m_castPipeline = pipeline;
    m_castVideoSrc = videoSrc;
    m_castAudioSrc = audioSrc;
    g_message("MediaPipeline: Cast pipeline started (video='%s' audio='%s')",
              videoCaps.c_str(), audioCaps.c_str());
    return true;
}

static void pushFrame(GstElement* appsrc, const uint8_t* data, size_t size, bool keyFrame) {
    if (!appsrc || !data || size == 0) return;
    GstBuffer* buf = gst_buffer_new_allocate(nullptr, size, nullptr);
    gst_buffer_fill(buf, 0, data, size);
    if (!keyFrame) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
    gst_app_src_push_buffer(GST_APP_SRC(appsrc), buf);  // takes ownership
}

void MediaPipeline::pushCastVideoFrame(const uint8_t* data, size_t size, bool keyFrame) {
    pushFrame(m_castVideoSrc, data, size, keyFrame);
}

void MediaPipeline::pushCastAudioFrame(const uint8_t* data, size_t size) {
    pushFrame(m_castAudioSrc, data, size, /*keyFrame=*/true);
}

void MediaPipeline::stopCast() {
    if (!m_castPipeline) return;
    gst_element_set_state(m_castPipeline, GST_STATE_NULL);
    gst_object_unref(m_castPipeline);
    m_castPipeline  = nullptr;
    m_castVideoSrc  = nullptr;
    m_castAudioSrc  = nullptr;
    m_castAudioSink = nullptr;
}

// ── Phase 8: Miracast MPEG-TS/RTP receive pipeline ────────────────────────────

bool MediaPipeline::initMiracastPipeline(void* /*qmlVideoItem*/, int udpPort, bool ipv6Source) {
    // D-09, D-10: Miracast MPEG-TS/RTP receive pipeline (RESEARCH.md Pattern 4).
    //
    // Static chain: udpsrc ! rtpjitterbuffer ! rtpmp2tdepay ! tsparse ! tsdemux (dynamic pads)
    // Video branch (pad-added): queue ! h264parse ! [vaapidecodebin|avdec_h264]
    //                           ! videoconvert ! appsink  (or fakesink)
    // Audio branch (pad-added): queue ! decodebin (AAC or LPCM — we advertise both)
    //                           ! audioconvert ! audioresample ! autoaudiosink
    //
    // tsdemux emits dynamic pads when it identifies TS stream contents via PAT/PMT.
    // Pre-create video/audio branches and add to bin before pad-added fires (same
    // pattern as initUriPipeline Phase 5 — D-05).

    // Clean up any previous Miracast pipeline
    if (m_miracastPipeline) {
        stopMiracast();
    }

    GstElement* pipeline    = gst_pipeline_new("miracast-pipeline");

    // Static source chain: udpsrc ! rtpmp2tdepay ! tsparse ! tsdemux
    GstElement* udpsrc      = gst_element_factory_make("udpsrc",       "mir-udpsrc");
    // Reorders late/out-of-order RTP packets before MPEG-TS demuxing
    GstElement* jitterbuf   = gst_element_factory_make("rtpjitterbuffer", "mir-jitterbuffer");
    GstElement* rtpmp2tdepay = gst_element_factory_make("rtpmp2tdepay", "mir-rtpmp2tdepay");
    GstElement* tsparse     = gst_element_factory_make("tsparse",      "mir-tsparse");
    GstElement* tsdemux     = gst_element_factory_make("tsdemux",      "mir-tsdemux");

    // Video branch (pre-created, linked in pad-added)
    GstElement* videoQueue  = gst_element_factory_make("queue",        "mir-videoqueue");
    GstElement* h264parse   = gst_element_factory_make("h264parse",    "mir-h264parse");

    // Hardware decoder: try vaapidecodebin first, fall back to avdec_h264 (same as AirPlay D-12)
    GstElement* videoDecode = gst_element_factory_make("vaapidecodebin", "mir-videodecode");
    if (!videoDecode) {
        g_message("MediaPipeline::initMiracastPipeline — vaapidecodebin not available, "
                  "falling back to avdec_h264");
        videoDecode = gst_element_factory_make("avdec_h264", "mir-videodecode");
    }

    GstElement* videoConvert = gst_element_factory_make("videoconvert", "mir-videoconvert");

    // Screen mirroring: show frames as soon as they decode (same as AirPlay/Cast).
    // Clock-synced presentation drops or stalls frames from this live source.
    GstElement* videoSink  = createVideoSink("mir-videosink", /*realtime=*/true);

    // Audio branch (pre-created, linked in pad-added)
    GstElement* audioQueue    = gst_element_factory_make("queue",        "mir-audioqueue");
    GstElement* audioDecode   = gst_element_factory_make("decodebin",    "mir-audiodecode");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert", "mir-audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample","mir-audioresample");
    // Headless (tests): no audio device either. CI machines have none, and a
    // failing audio sink stops the whole stream, video included.
    GstElement* audioSink     = m_videoFrameCallback
        ? makeAudioSink("mir-audiosink")
        : gst_element_factory_make("fakesink", "mir-audiosink");

    // Verify all mandatory elements were created
    const bool allCreated = pipeline && udpsrc && jitterbuf && rtpmp2tdepay && tsparse && tsdemux &&
                            videoQueue && h264parse && videoDecode && videoConvert && videoSink &&
                            audioQueue && audioDecode && audioConvert &&
                            audioResample && audioSink;

    if (!allCreated) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to create one or more GStreamer elements");
        // Unref any successfully created elements to avoid leaks
        if (pipeline)      gst_object_unref(pipeline);
        if (udpsrc)        gst_object_unref(udpsrc);
        if (jitterbuf)     gst_object_unref(jitterbuf);
        if (rtpmp2tdepay)  gst_object_unref(rtpmp2tdepay);
        if (tsparse)       gst_object_unref(tsparse);
        if (tsdemux)       gst_object_unref(tsdemux);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (h264parse)     gst_object_unref(h264parse);
        if (videoDecode)   gst_object_unref(videoDecode);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        if (audioQueue)    gst_object_unref(audioQueue);
        if (audioDecode)   gst_object_unref(audioDecode);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (audioSink)     gst_object_unref(audioSink);
        return false;
    }

    // Configure udpsrc: bind to the negotiated RTP port
    // caps describe the incoming RTP stream: MP2T (MPEG-TS) with 90kHz clock
    GstCaps* udpCaps = gst_caps_from_string(
        "application/x-rtp,media=video,clock-rate=90000,encoding-name=MP2T");
    // Listen on the source's address family. udpsrc defaults to 0.0.0.0, which is
    // IPv4 only: when Windows resolves our host name to an IPv6 address, RTSP runs
    // over IPv6 and so does the RTP stream, which then never arrived. On Linux and
    // macOS "::" gives a dual-stack socket, so IPv4 packets still arrive too (not
    // on Windows). IPv4 sources keep 0.0.0.0, which also works where IPv6 is
    // disabled.
    g_object_set(udpsrc,
        "address", ipv6Source ? "::" : "0.0.0.0",
        "port", udpPort,
        "caps", udpCaps,
        nullptr);
    gst_caps_unref(udpCaps);
    // Larger socket buffer: a 1080p IDR frame is hundreds of packets in one burst
    g_object_set(udpsrc, "buffer-size", 4 * 1024 * 1024, nullptr);
    g_object_set(jitterbuf, "latency", 100, nullptr);  // ms

    // Add all elements to the pipeline bin before linking
    gst_bin_add_many(GST_BIN(pipeline),
        udpsrc, jitterbuf, rtpmp2tdepay, tsparse, tsdemux,
        videoQueue, h264parse, videoDecode, videoConvert, videoSink,
        audioQueue, audioDecode, audioConvert, audioResample, audioSink,
        nullptr);

    // Link the static chain: udpsrc ! rtpjitterbuffer ! rtpmp2tdepay ! tsparse ! tsdemux
    // Do NOT link tsdemux output yet — tsdemux pads are dynamic (Pitfall 4)
    if (!gst_element_link_many(udpsrc, jitterbuf, rtpmp2tdepay, tsparse, tsdemux, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link static source chain");
        gst_object_unref(pipeline);
        return false;
    }

    // Pre-link the video branch internal chain (up to videosink) — not yet connected to tsdemux
    if (!gst_element_link_many(videoQueue, h264parse, videoDecode, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Pre-link the audio branch internal chain
    // Sources may pick either codec from our M3 wfd_audio_codecs (LPCM is mandatory in
    // the Wi-Fi Display spec); decodebin selects avdec_aac or dvdlpcmdec accordingly.
    g_object_set(audioDecode, "async-handling", FALSE, nullptr);
    g_signal_connect_data(audioDecode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                          new DecodebinLink{"audio/", audioConvert}, DecodebinLink::free,
                          GConnectFlags(0));
    if (!gst_element_link(audioQueue, audioDecode) ||
        !gst_element_link_many(audioConvert, audioResample, audioSink, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link audio branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect tsdemux pad-added signal to dynamically link video/audio branches
    // Detect pad type from GstCaps: "video/x-h264" -> video queue, "audio/*" -> audio queue
    // (RESEARCH.md Pitfall 4, Pattern 4)
    struct MiracastPadHelper {
        GstElement* videoQueue;
        GstElement* audioQueue;

        static void callback(GstElement* /*tsdemux*/, GstPad* pad, gpointer data) {
            auto* self = static_cast<MiracastPadHelper*>(data);

            // Determine pad type from caps
            GstCaps* caps = gst_pad_get_current_caps(pad);
            if (!caps) caps = gst_pad_query_caps(pad, nullptr);
            if (!caps) return;

            // The name points into caps: use it before unreffing them
            const gchar* mediaType = gst_structure_get_name(gst_caps_get_structure(caps, 0));
            if (g_str_has_prefix(mediaType, "video/x-h264")) {
                link(pad, self->videoQueue);
            } else if (g_str_has_prefix(mediaType, "audio/")) {
                link(pad, self->audioQueue);
            } else {
                g_message("MiracastPadHelper: ignoring unknown pad type '%s'", mediaType);
            }
            gst_caps_unref(caps);
        }

        // When the stream's program changes (e.g. audio appears after video),
        // tsdemux adds the new pads before removing the old ones. The new pad
        // must take over the queue, or its branch gets no more data.
        static void link(GstPad* pad, GstElement* queue) {
            GstPad* sinkPad = gst_element_get_static_pad(queue, "sink");
            if (!sinkPad) return;
            if (GstPad* oldPad = gst_pad_get_peer(sinkPad)) {
                gst_pad_unlink(oldPad, sinkPad);
                gst_object_unref(oldPad);
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("MiracastPadHelper: failed to link %s to %s",
                          GST_PAD_NAME(pad), GST_OBJECT_NAME(queue));
            }
            gst_object_unref(sinkPad);
        }
    };

    // Freed with the signal handler when tsdemux is destroyed
    g_signal_connect_data(tsdemux, "pad-added", G_CALLBACK(MiracastPadHelper::callback),
                          new MiracastPadHelper{videoQueue, audioQueue},
                          [](gpointer data, GClosure*) {
                              delete static_cast<MiracastPadHelper*>(data);
                          },
                          GConnectFlags(0));

    m_miracastPipeline = pipeline;
    m_miracastFrames = 0;
    m_miracastErrors = 0;

    // Count decoded video frames reaching the sink (drives IDR requests in
    // MiracastHandler and logs the first frame for diagnostics).
    GstPad* sinkPad = gst_element_get_static_pad(videoSink, "sink");
    gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad*, GstPadProbeInfo*, gpointer self) -> GstPadProbeReturn {
            auto* mp = static_cast<MediaPipeline*>(self);
            if (mp->m_miracastFrames.fetch_add(1) == 0) {
                g_message("MediaPipeline: first Miracast video frame decoded");
            }
            return GST_PAD_PROBE_OK;
        }, this, nullptr);
    gst_object_unref(sinkPad);

    // Log errors/warnings (missing decoder, caps failures, ...) instead of failing
    // silently, and count them for MiracastHandler's IDR requests.
    //
    // A sync handler, not gst_bus_add_watch(): a watch is dispatched by the GLib
    // main loop, which Qt only runs on Linux, so on Windows/macOS it would never
    // fire and the bus would queue every message for the whole session. The
    // handler runs on streaming threads and drops every message (nothing else
    // reads this bus). It is removed in stopMiracast().
    GstBus* bus = gst_element_get_bus(m_miracastPipeline);
    gst_bus_set_sync_handler(bus, [](GstBus*, GstMessage* msg, gpointer self) -> GstBusSyncReply {
        GError* err = nullptr;
        gchar*  dbg = nullptr;
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR:
            static_cast<MediaPipeline*>(self)->m_miracastErrors++;
            gst_message_parse_error(msg, &err, &dbg);
            g_warning("Miracast pipeline error from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            break;
        case GST_MESSAGE_WARNING:
            // tsdemux CONTINUITY / decoder warnings: lost packets, picture corrupt
            static_cast<MediaPipeline*>(self)->m_miracastErrors++;
            gst_message_parse_warning(msg, &err, &dbg);
            g_warning("Miracast pipeline warning from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            break;
        default:
            break;
        }
        if (err) g_error_free(err);
        g_free(dbg);
        return GST_BUS_DROP;
    }, this, nullptr);
    gst_object_unref(bus);

    // Start in PAUSED — MiracastHandler transitions to PLAYING when PLAY is received (M7)
    GstStateChangeReturn ret = gst_element_set_state(m_miracastPipeline, GST_STATE_PAUSED);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::initMiracastPipeline — GST_STATE_CHANGE_FAILURE on PAUSED");
        gst_element_set_state(m_miracastPipeline, GST_STATE_NULL);
        gst_object_unref(m_miracastPipeline);
        m_miracastPipeline = nullptr;
        return false;
    }

    g_message("MediaPipeline::initMiracastPipeline — pipeline created and PAUSED (udp %s port %d)",
              ipv6Source ? "[::]" : "0.0.0.0", udpPort);
    return true;
}

bool MediaPipeline::playMiracast() {
    if (!m_miracastPipeline) {
        g_warning("MediaPipeline::playMiracast — no Miracast pipeline");
        return false;
    }
    if (gst_element_set_state(m_miracastPipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::playMiracast — GST_STATE_CHANGE_FAILURE on PLAYING");
        return false;
    }
    g_message("MediaPipeline::playMiracast — pipeline PLAYING");
    return true;
}

void MediaPipeline::stopMiracast() {
    if (m_miracastPipeline) {
        // NULL first: streaming threads (which call the sync handler) are stopped
        gst_element_set_state(m_miracastPipeline, GST_STATE_NULL);
        GstBus* bus = gst_element_get_bus(m_miracastPipeline);
        gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
        gst_object_unref(bus);
        gst_object_unref(m_miracastPipeline);
        m_miracastPipeline = nullptr;
        g_message("MediaPipeline::stopMiracast — pipeline stopped and cleaned up");
    }
}

} // namespace airshow
