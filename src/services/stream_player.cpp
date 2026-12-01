#include "services/stream_player.hpp"

#include <glib.h>
#include <gio/gio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace iptv {

namespace {

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string language_display_name(const std::string& raw_code) {
    std::string code = to_lower_ascii(trim_ascii(raw_code));
    if (code.empty() || code == "und") return "";

    // Handle multi-language tags like "fin,swe" by formatting the first or joining
    auto single_lang = [](const std::string& c) -> std::string {
        if (c == "fin" || c == "fi") return "Finnish";
        if (c == "swe" || c == "sv") return "Swedish";
        if (c == "eng" || c == "en") return "English";
        if (c == "nor" || c == "nob" || c == "nno" || c == "no") return "Norwegian";
        if (c == "dan" || c == "da") return "Danish";
        if (c == "deu" || c == "ger" || c == "de") return "German";
        if (c == "fra" || c == "fre" || c == "fr") return "French";
        if (c == "spa" || c == "es") return "Spanish";
        if (c == "ita" || c == "it") return "Italian";
        if (c == "por" || c == "pt") return "Portuguese";
        if (c == "nld" || c == "dut" || c == "nl") return "Dutch";
        if (c == "rus" || c == "ru") return "Russian";
        if (c == "pol" || c == "pl") return "Polish";
        if (c == "est" || c == "et") return "Estonian";
        if (c == "isl" || c == "ice" || c == "is") return "Icelandic";
        if (c == "ara" || c == "ar") return "Arabic";
        if (c == "tur" || c == "tr") return "Turkish";
        if (c == "jpn" || c == "ja") return "Japanese";
        if (c == "kor" || c == "ko") return "Korean";
        if (c == "zho" || c == "chi" || c == "zh") return "Chinese";
        if (c == "ukr" || c == "uk") return "Ukrainian";
        if (c == "ces" || c == "cze" || c == "cs") return "Czech";
        if (c == "hun" || c == "hu") return "Hungarian";
        if (c == "ell" || c == "gre" || c == "el") return "Greek";
        if (c == "heb" || c == "he") return "Hebrew";
        if (c == "sme" || c == "se") return "Northern Sami";
        std::string upper = c;
        for (char& ch : upper) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return upper;
    };

    size_t comma = code.find(',');
    if (comma == std::string::npos) {
        return single_lang(code);
    }
    std::string out;
    size_t pos = 0;
    while (pos < code.size()) {
        size_t next = code.find(',', pos);
        std::string part = (next == std::string::npos) ? code.substr(pos) : code.substr(pos, next - pos);
        part = trim_ascii(part);
        if (!part.empty() && part != "und") {
            if (!out.empty()) out += " / ";
            out += single_lang(part);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return out;
}

std::string short_codec_tag(const std::string& codec) {
    std::string c = to_lower_ascii(codec);
    if (c == "dvb_subtitle" || c == "dvbsub") return "DVB";
    if (c == "dvb_teletext") return "Teletext";
    if (c == "subrip" || c == "srt") return "SRT";
    if (c == "webvtt") return "WebVTT";
    if (c == "ass" || c == "ssa") return "ASS";
    if (c == "dvd_subtitle" || c == "dvdsub") return "DVD";
    if (c == "hdmv_pgs_subtitle" || c == "pgssub") return "PGS";
    if (c == "eia_608" || c == "cea_608") return "CC";
    if (c == "mov_text") return "Text";
    return "";
}

} // namespace

std::string SubtitleTrack::display_label() const {
    std::string lang_name = language_display_name(language);
    std::string label;
    if (!lang_name.empty() && !title.empty()) {
        if (to_lower_ascii(title) == to_lower_ascii(lang_name)) {
            label = title;
        } else {
            label = lang_name + " — " + title;
        }
    } else if (!title.empty()) {
        label = title;
    } else if (!lang_name.empty()) {
        label = lang_name;
    } else {
        label = "Subtitle Track " + std::to_string(subtitle_index + 1);
    }

    if (hearing_impaired) {
        label += " (HI)";
    }
    std::string tag = short_codec_tag(codec);
    if (!tag.empty()) {
        label += " [" + tag + "]";
    }
    return label;
}

std::vector<SubtitleTrack> StreamPlayer::parse_ffmpeg_subtitle_tracks(const std::string& ffmpeg_stderr) {
    std::vector<SubtitleTrack> tracks;
    std::istringstream iss(ffmpeg_stderr);
    std::string line;
    bool in_input0 = false;
    int current_track_idx = -1;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::string trimmed = trim_ascii(line);
        if (trimmed.empty()) continue;

        if (!line.empty() && !std::isspace(static_cast<unsigned char>(line[0]))) {
            if (line.starts_with("Input #0")) {
                in_input0 = true;
                current_track_idx = -1;
                continue;
            }
            if (in_input0 && (line.starts_with("Output #") || line.starts_with("Stream mapping:") ||
                              line.starts_with("Input #"))) {
                break;
            }
        }

        if (!in_input0) continue;

        if (trimmed.starts_with("Stream #0:")) {
            current_track_idx = -1;
            size_t sub_pos = trimmed.find(": Subtitle:");
            if (sub_pos == std::string::npos) continue;

            SubtitleTrack track;
            track.subtitle_index = static_cast<int>(tracks.size());

            // Parse stream index after "Stream #0:"
            size_t idx_start = std::strlen("Stream #0:");
            size_t idx_end = idx_start;
            while (idx_end < sub_pos && std::isdigit(static_cast<unsigned char>(trimmed[idx_end]))) {
                ++idx_end;
            }
            if (idx_end > idx_start) {
                try {
                    track.stream_index = std::stoi(trimmed.substr(idx_start, idx_end - idx_start));
                } catch (...) {
                    track.stream_index = track.subtitle_index;
                }
            }

            // Extract optional language tag "(fin)" between "Stream #0:N" and ": Subtitle:"
            std::string header_part = trimmed.substr(idx_end, sub_pos - idx_end);
            size_t lp = header_part.find('(');
            size_t rp = (lp != std::string::npos) ? header_part.find(')', lp + 1) : std::string::npos;
            if (lp != std::string::npos && rp != std::string::npos && rp > lp + 1) {
                track.language = trim_ascii(header_part.substr(lp + 1, rp - lp - 1));
            }

            // Parse codec and dispositions after ": Subtitle:"
            std::string rest = trim_ascii(trimmed.substr(sub_pos + std::strlen(": Subtitle:")));
            size_t codec_end = 0;
            while (codec_end < rest.size() &&
                   !std::isspace(static_cast<unsigned char>(rest[codec_end])) &&
                   rest[codec_end] != ',' && rest[codec_end] != '(') {
                ++codec_end;
            }
            track.codec = to_lower_ascii(rest.substr(0, codec_end));
            std::string rest_lower = to_lower_ascii(rest);
            if (rest_lower.find("hearing impaired") != std::string::npos) {
                track.hearing_impaired = true;
            }

            tracks.push_back(std::move(track));
            current_track_idx = static_cast<int>(tracks.size()) - 1;
        } else if (current_track_idx >= 0) {
            if (trimmed.starts_with("Program ")) {
                current_track_idx = -1;
            } else if (trimmed.starts_with("title")) {
                size_t colon = trimmed.find(':');
                if (colon != std::string::npos) {
                    std::string key = trim_ascii(trimmed.substr(0, colon));
                    if (key == "title") {
                        tracks[current_track_idx].title = trim_ascii(trimmed.substr(colon + 1));
                    }
                }
            }
        }
    }

    return tracks;
}

bool StreamPlayer::is_bitmap_subtitle_codec(const std::string& codec) {
    std::string c = to_lower_ascii(trim_ascii(codec));
    return c.empty() || c == "dvb_subtitle" || c == "dvbsub" ||
           c == "dvd_subtitle" || c == "dvdsub" ||
           c == "hdmv_pgs_subtitle" || c == "pgssub" || c == "xsub";
}

namespace {

std::string strip_subtitle_markup(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool in_angle = false;
    bool in_brace = false;
    for (char c : raw) {
        if (c == '<') {
            in_angle = true;
            continue;
        }
        if (c == '>' && in_angle) {
            in_angle = false;
            continue;
        }
        if (c == '{') {
            in_brace = true;
            continue;
        }
        if (c == '}' && in_brace) {
            in_brace = false;
            continue;
        }
        if (!in_angle && !in_brace) {
            out.push_back(c);
        }
    }
    return trim_ascii(out);
}

guint parse_srt_cue_duration_ms(const std::string& timing_line) {
    auto parse_ts_ms = [](const std::string& s) -> int64_t {
        int h = 0, m = 0, sec = 0, ms = 0;
        if (std::sscanf(s.c_str(), "%d:%d:%d,%d", &h, &m, &sec, &ms) == 4 ||
            std::sscanf(s.c_str(), "%d:%d:%d.%d", &h, &m, &sec, &ms) == 4) {
            return (static_cast<int64_t>(h) * 3600 + m * 60 + sec) * 1000 + ms;
        }
        return -1;
    };
    size_t arrow = timing_line.find("-->");
    if (arrow == std::string::npos) return 5000;
    int64_t t0 = parse_ts_ms(trim_ascii(timing_line.substr(0, arrow)));
    int64_t t1 = parse_ts_ms(trim_ascii(timing_line.substr(arrow + 3)));
    if (t0 >= 0 && t1 > t0) {
        int64_t diff = t1 - t0;
        if (diff < 1500) diff = 1500;
        if (diff > 10000) diff = 10000;
        return static_cast<guint>(diff);
    }
    return 5000;
}

} // namespace

std::vector<std::string> StreamPlayer::build_ffmpeg_play_args(
    const std::string& stream_url,
    int subtitle_index,
    const std::string& subtitle_codec,
    int text_subtitle_pipe_fd) {
    std::vector<std::string> args = {
        "ffmpeg",
        "-nostdin",
        "-hide_banner",
        "-loglevel", "info",
        "-nostats",
        "-fflags", "+genpts+igndts+discardcorrupt"
    };

    if (stream_url.starts_with("http://") || stream_url.starts_with("https://")) {
        args.insert(args.end(), {
            "-user_agent", "VLC/3.0.20 LibVLC/3.0.20",
            "-reconnect", "1",
            "-reconnect_at_eof", "1",
            "-reconnect_streamed", "1",
            "-reconnect_on_network_error", "1",
            "-reconnect_on_http_error", "4xx,5xx",
            "-reconnect_delay_max", "10",
            "-rw_timeout", "10000000"
        });
    } else if (stream_url.starts_with("file://") || stream_url.starts_with("/")) {
        args.insert(args.end(), {"-re"});
    }

    std::string codec_lower = to_lower_ascii(trim_ascii(subtitle_codec));
    bool use_bitmap_overlay = (subtitle_index >= 0 && is_bitmap_subtitle_codec(codec_lower));
    if (subtitle_index >= 0 && codec_lower == "dvb_teletext") {
        // libzvbi_teletextdec defaults to bitmap output; request UTF-8 text subtitle pages
        args.insert(args.end(), {
            "-txt_format", "text",
            "-txt_page", "subtitle"
        });
    }

    args.insert(args.end(), {
        "-probesize", "1500000",
        "-analyzeduration", "1500000",
        "-i", stream_url
    });

    if (use_bitmap_overlay) {
        // Composite DVB/DVD/PGS bitmap subtitles onto the video inside FFmpeg so GtkMediaFile
        // always receives a pure Video + Audio MPEG-TS stream (GtkGstMediaFile stalls on
        // sparse subtitle tracks inside its input pipe). Note: do NOT pass -fix_sub_duration
        // on live streams, as it buffers each subtitle until the next one arrives and causes
        // overlay to drop them as late. scale=rw:rh scales 720x576 DVB canvases to HD/FHD.
        std::string filter = "[0:s:" + std::to_string(subtitle_index) +
                             "][0:v:0]scale=rw:rh[sub];[0:v:0][sub]overlay=eof_action=pass:shortest=0[v]";
        args.insert(args.end(), {
            "-filter_complex", filter,
            "-map", "[v]",
            "-map", "0:a:0?",
            "-c:v", "libx264",
            "-preset", "ultrafast",
            "-tune", "zerolatency",
            "-crf", "22",
            "-pix_fmt", "yuv420p",
            "-c:a", "copy",
            "-mpegts_flags", "+resend_headers+pat_pmt_at_frames",
            "-flush_packets", "1",
            "-f", "mpegts",
            "pipe:1"
        });
        return args;
    }

    // Zero-transcode (-c copy) pure Video + Audio MPEG-TS stream pipe into GTK4's
    // hardware-accelerated GStreamer/GL/DMABUF MediaStream sink.
    args.insert(args.end(), {
        "-map", "0:v:0?",
        "-map", "0:a:0?",
        "-c", "copy",
        "-mpegts_flags", "+resend_headers+pat_pmt_at_frames",
        "-flush_packets", "1",
        "-f", "mpegts",
        "pipe:1"
    });

    // For text & teletext subtitles, output live UTF-8 SRT cues on a second pipe fd so the
    // GTK4 overlay renders them natively without touching the zero-copy video/audio pipeline.
    if (subtitle_index >= 0 && text_subtitle_pipe_fd >= 0) {
        std::string sub_map = "0:s:" + std::to_string(subtitle_index) + "?";
        std::string sub_pipe = "pipe:" + std::to_string(text_subtitle_pipe_fd);
        args.insert(args.end(), {
            "-map", sub_map,
            "-c:s", "srt",
            "-flush_packets", "1",
            "-f", "srt",
            sub_pipe
        });
    }
    return args;
}

struct StreamPlayer::Impl {
    mutable std::mutex mtx;
    AppConfig config;
    StatusCallback status_cb;
    FullscreenToggleCallback fullscreen_cb;
    SubtitlesChangedCallback subtitles_cb;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    GtkWidget* overlay = nullptr;
    GtkWidget* offload = nullptr;
    GtkWidget* picture = nullptr;
    GtkWidget* status_box = nullptr;
    GtkWidget* spinner = nullptr;
    GtkWidget* status_label = nullptr;
    GtkWidget* subtitle_overlay_label = nullptr;

    GtkMediaFile* media_file = nullptr;
    GInputStream* pending_stream = nullptr;
    bool media_realized = false;

    std::atomic<PlayerState> state{PlayerState::Stopped};
    std::atomic<bool> user_stopped{true};
    std::atomic<int> reconnect_attempts{0};
    std::atomic<uint64_t> frames_rendered{0};
    std::atomic<std::time_t> last_frame_time{0};
    std::atomic<int> session_gen{0};
    std::atomic<bool> muted{false};
    std::atomic<double> user_volume{1.0};
    std::atomic<double> current_gain{1.0};

    Channel current_channel;
    std::string status_message = "Select a channel or load an M3U playlist to begin.";
    std::vector<SubtitleTrack> available_subtitles;
    int selected_subtitle_index = -1;
    std::string selected_subtitle_codec;

    GSubprocess* video_proc = nullptr;
    guint watchdog_timer_id = 0;
    guint reconnect_timer_id = 0;
    guint fade_timer_id = 0;
    guint subtitle_clear_timer_id = 0;

    Impl() {
        overlay = gtk_overlay_new();
        g_object_ref_sink(overlay);
        gtk_widget_set_hexpand(overlay, TRUE);
        gtk_widget_set_vexpand(overlay, TRUE);
        gtk_widget_add_css_class(overlay, "osd");

        picture = gtk_picture_new();
        gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_hexpand(picture, TRUE);
        gtk_widget_set_vexpand(picture, TRUE);

        // Enable GTK 4.14+ hardware graphics offload (direct Wayland DMABUF scanout)
        offload = gtk_graphics_offload_new(picture);
        gtk_graphics_offload_set_enabled(GTK_GRAPHICS_OFFLOAD(offload), GTK_GRAPHICS_OFFLOAD_ENABLED);
        gtk_overlay_set_child(GTK_OVERLAY(overlay), offload);

        g_signal_connect(
            picture, "realize",
            G_CALLBACK(+[](GtkWidget* w, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                if (self->media_file && !self->media_realized) {
                    if (GtkNative* nat = gtk_widget_get_native(w)) {
                        if (GdkSurface* surf = gtk_native_get_surface(nat)) {
                            gtk_media_stream_realize(GTK_MEDIA_STREAM(self->media_file), surf);
                            self->media_realized = true;
                            if (self->pending_stream) {
                                gtk_media_file_set_input_stream(self->media_file, self->pending_stream);
                                g_object_unref(self->pending_stream);
                                self->pending_stream = nullptr;
                            }
                        }
                    }
                }
            }),
            this);

        g_signal_connect(
            picture, "unrealize",
            G_CALLBACK(+[](GtkWidget* w, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                if (self->media_file && self->media_realized) {
                    if (GtkNative* nat = gtk_widget_get_native(w)) {
                        if (GdkSurface* surf = gtk_native_get_surface(nat)) {
                            gtk_media_stream_unrealize(GTK_MEDIA_STREAM(self->media_file), surf);
                        }
                    }
                    self->media_realized = false;
                }
            }),
            this);

        // Double-click on video surface toggles fullscreen
        GtkGesture* dbl_click = gtk_gesture_click_new();
        g_signal_connect(
            dbl_click, "released",
            G_CALLBACK(+[](GtkGestureClick*, int n_press, double, double, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                if (n_press == 2 && self->fullscreen_cb) {
                    self->fullscreen_cb();
                }
            }),
            this);
        gtk_widget_add_controller(overlay, GTK_EVENT_CONTROLLER(dbl_click));

        status_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_halign(status_box, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(status_box, GTK_ALIGN_CENTER);
        gtk_widget_set_can_target(status_box, FALSE);

        spinner = gtk_spinner_new();
        gtk_widget_set_size_request(spinner, 36, 36);
        gtk_widget_set_visible(spinner, FALSE);

        status_label = gtk_label_new(status_message.c_str());
        gtk_label_set_wrap(GTK_LABEL(status_label), TRUE);
        gtk_widget_add_css_class(status_label, "title-4");

        gtk_box_append(GTK_BOX(status_box), spinner);
        gtk_box_append(GTK_BOX(status_box), status_label);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), status_box);

        // Native GTK4 text subtitle overlay (used for SRT/WebVTT/ASS/Teletext/CC tracks)
        subtitle_overlay_label = gtk_label_new("");
        gtk_widget_set_halign(subtitle_overlay_label, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(subtitle_overlay_label, GTK_ALIGN_END);
        gtk_widget_set_margin_bottom(subtitle_overlay_label, 36);
        gtk_widget_set_margin_start(subtitle_overlay_label, 40);
        gtk_widget_set_margin_end(subtitle_overlay_label, 40);
        gtk_widget_set_can_target(subtitle_overlay_label, FALSE);
        gtk_label_set_wrap(GTK_LABEL(subtitle_overlay_label), TRUE);
        gtk_label_set_justify(GTK_LABEL(subtitle_overlay_label), GTK_JUSTIFY_CENTER);
        gtk_widget_add_css_class(subtitle_overlay_label, "iptv-subtitle-cue");
        gtk_widget_set_visible(subtitle_overlay_label, FALSE);

        static bool subtitle_css_loaded = false;
        if (!subtitle_css_loaded) {
            if (GdkDisplay* disp = gdk_display_get_default()) {
                GtkCssProvider* css = gtk_css_provider_new();
                gtk_css_provider_load_from_string(
                    css,
                    ".iptv-subtitle-cue {"
                    "  background-color: rgba(0, 0, 0, 0.72);"
                    "  color: #ffffff;"
                    "  font-size: 20px;"
                    "  font-weight: 600;"
                    "  padding: 6px 14px;"
                    "  border-radius: 8px;"
                    "  text-shadow: 0 1px 3px rgba(0, 0, 0, 0.9);"
                    "}");
                gtk_style_context_add_provider_for_display(
                    disp, GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
                g_object_unref(css);
                subtitle_css_loaded = true;
            }
        }
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), subtitle_overlay_label);

        watchdog_timer_id = g_timeout_add_seconds(
            1,
            [](gpointer data) -> gboolean {
                static_cast<Impl*>(data)->on_watchdog_tick();
                return G_SOURCE_CONTINUE;
            },
            this);
    }

    ~Impl() {
        alive->store(false);
        if (watchdog_timer_id > 0) {
            g_source_remove(watchdog_timer_id);
            watchdog_timer_id = 0;
        }
        if (reconnect_timer_id > 0) {
            g_source_remove(reconnect_timer_id);
            reconnect_timer_id = 0;
        }
        if (fade_timer_id > 0) {
            g_source_remove(fade_timer_id);
            fade_timer_id = 0;
        }
        if (subtitle_clear_timer_id > 0) {
            g_source_remove(subtitle_clear_timer_id);
            subtitle_clear_timer_id = 0;
        }
        stop_internal();
        if (overlay) {
            g_object_unref(overlay);
            overlay = nullptr;
        }
    }

    void clear_subtitle_overlay() {
        if (subtitle_clear_timer_id > 0) {
            g_source_remove(subtitle_clear_timer_id);
            subtitle_clear_timer_id = 0;
        }
        if (subtitle_overlay_label && GTK_IS_LABEL(subtitle_overlay_label)) {
            gtk_label_set_text(GTK_LABEL(subtitle_overlay_label), "");
            gtk_widget_set_visible(subtitle_overlay_label, FALSE);
        }
    }

    void show_subtitle_cue(const std::string& text, guint duration_ms) {
        if (subtitle_clear_timer_id > 0) {
            g_source_remove(subtitle_clear_timer_id);
            subtitle_clear_timer_id = 0;
        }
        if (!subtitle_overlay_label || !GTK_IS_LABEL(subtitle_overlay_label)) return;
        if (text.empty()) {
            gtk_label_set_text(GTK_LABEL(subtitle_overlay_label), "");
            gtk_widget_set_visible(subtitle_overlay_label, FALSE);
            return;
        }
        gtk_label_set_text(GTK_LABEL(subtitle_overlay_label), text.c_str());
        gtk_widget_set_visible(subtitle_overlay_label, TRUE);
        subtitle_clear_timer_id = g_timeout_add(
            duration_ms,
            [](gpointer data) -> gboolean {
                auto* self = static_cast<Impl*>(data);
                self->subtitle_clear_timer_id = 0;
                if (self->subtitle_overlay_label && GTK_IS_LABEL(self->subtitle_overlay_label)) {
                    gtk_label_set_text(GTK_LABEL(self->subtitle_overlay_label), "");
                    gtk_widget_set_visible(self->subtitle_overlay_label, FALSE);
                }
                return G_SOURCE_REMOVE;
            },
            this);
    }

    void emit_subtitles_changed() {
        std::vector<SubtitleTrack> tracks;
        int sel = -1;
        SubtitlesChangedCallback cb;
        {
            std::lock_guard<std::mutex> lock(mtx);
            tracks = available_subtitles;
            sel = selected_subtitle_index;
            cb = subtitles_cb;
        }
        if (!cb) return;
        struct SubNotify {
            std::shared_ptr<std::atomic<bool>> alive_flag;
            SubtitlesChangedCallback cb;
            std::vector<SubtitleTrack> tracks;
            int selected;
        };
        auto* payload = new SubNotify{alive, std::move(cb), std::move(tracks), sel};
        g_idle_add(
            [](gpointer data) -> gboolean {
                auto* p = static_cast<SubNotify*>(data);
                if (p->alive_flag->load() && p->cb) {
                    p->cb(p->tracks, p->selected);
                }
                delete p;
                return G_SOURCE_REMOVE;
            },
            payload);
    }

    // Keep audio streaming ON (muted = FALSE) at all times so GStreamer's audio clock and
    // pipeline never pause or reconfigure, while controlling output amplitude via stream volume (0.0..1.0).
    void apply_stream_gain(double gain) {
        double clamped = std::clamp(gain, 0.0, 1.0);
        current_gain.store(clamped);
        if (media_file) {
            GtkMediaStream* ms = GTK_MEDIA_STREAM(media_file);
            gtk_media_stream_set_muted(ms, FALSE);
            gtk_media_stream_set_volume(ms, clamped);
        }
    }

    void start_gain_fade(double target_gain) {
        if (fade_timer_id > 0) {
            g_source_remove(fade_timer_id);
            fade_timer_id = 0;
        }
        double target = std::clamp(target_gain, 0.0, 1.0);
        if (!media_file) {
            current_gain.store(target);
            return;
        }
        auto* target_ptr = new std::pair<Impl*, double>(this, target);
        fade_timer_id = g_timeout_add_full(
            G_PRIORITY_DEFAULT,
            20,
            [](gpointer data) -> gboolean {
                auto* p = static_cast<std::pair<Impl*, double>*>(data);
                Impl* self = p->first;
                double tgt = p->second;
                double cur = self->current_gain.load();
                double diff = tgt - cur;
                if (std::abs(diff) <= 0.06) {
                    self->apply_stream_gain(tgt);
                    self->fade_timer_id = 0;
                    return G_SOURCE_REMOVE;
                }
                double step = (diff > 0.0) ? std::max(0.05, diff * 0.28) : std::min(-0.05, diff * 0.28);
                self->apply_stream_gain(cur + step);
                return G_SOURCE_CONTINUE;
            },
            target_ptr,
            +[](gpointer data) { delete static_cast<std::pair<Impl*, double>*>(data); });
    }

    PlayerStatus snapshot_locked() const {
        PlayerStatus st;
        st.state = state.load();
        st.channel = current_channel;
        st.reconnect_attempts = reconnect_attempts.load();
        st.frames_rendered = frames_rendered.load();
        st.message = status_message;
        return st;
    }

    void emit_status() {
        PlayerStatus st;
        StatusCallback cb;
        {
            std::lock_guard<std::mutex> lock(mtx);
            st = snapshot_locked();
            cb = status_cb;
        }
        g_idle_add(
            [](gpointer data) -> gboolean {
                auto* pack = static_cast<std::tuple<Impl*, StatusCallback, PlayerStatus>*>(data);
                Impl* self = std::get<0>(*pack);
                const PlayerStatus& s = std::get<2>(*pack);

                if (self->status_label && GTK_IS_LABEL(self->status_label)) {
                    gtk_label_set_text(GTK_LABEL(self->status_label), s.message.c_str());
                }
                if (self->spinner && GTK_IS_SPINNER(self->spinner)) {
                    bool spinning = (s.state == PlayerState::Connecting || s.state == PlayerState::Reconnecting);
                    gtk_widget_set_visible(self->spinner, spinning ? TRUE : FALSE);
                    if (spinning) gtk_spinner_start(GTK_SPINNER(self->spinner));
                    else gtk_spinner_stop(GTK_SPINNER(self->spinner));
                }
                if (self->status_box && GTK_IS_WIDGET(self->status_box)) {
                    gtk_widget_set_visible(self->status_box, (s.state != PlayerState::Playing) ? TRUE : FALSE);
                }

                if (std::get<1>(*pack)) {
                    std::get<1>(*pack)(s);
                }
                delete pack;
                return G_SOURCE_REMOVE;
            },
            new std::tuple<Impl*, StatusCallback, PlayerStatus>(this, std::move(cb), std::move(st)));
    }

    void teardown_media_file() {
        clear_subtitle_overlay();
        if (pending_stream) {
            g_object_unref(pending_stream);
            pending_stream = nullptr;
        }
        if (media_file) {
            g_signal_handlers_disconnect_by_data(media_file, this);
            gtk_media_stream_pause(GTK_MEDIA_STREAM(media_file));
            if (media_realized && picture && gtk_widget_get_realized(picture)) {
                if (GtkNative* nat = gtk_widget_get_native(picture)) {
                    if (GdkSurface* surf = gtk_native_get_surface(nat)) {
                        gtk_media_stream_unrealize(GTK_MEDIA_STREAM(media_file), surf);
                    }
                }
            }
            media_realized = false;
            if (picture && GTK_IS_PICTURE(picture)) {
                gtk_picture_set_paintable(GTK_PICTURE(picture), nullptr);
            }
            gtk_media_file_clear(media_file);
            g_object_unref(media_file);
            media_file = nullptr;
        }
    }

    void spawn_ffmpeg_stream(int gen) {
        std::string url;
        std::string ch_name;
        int sub_idx = -1;
        std::string sub_codec;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (user_stopped.load() || gen != session_gen.load()) return;
            url = current_channel.stream_url;
            ch_name = current_channel.name;
            sub_idx = selected_subtitle_index;
            sub_codec = selected_subtitle_codec;
        }

        teardown_media_file();

        bool use_text_sub_pipe = (sub_idx >= 0 && !is_bitmap_subtitle_codec(sub_codec));
        int sub_pipe_fds[2] = {-1, -1};
        int child_sub_fd = -1;
        if (use_text_sub_pipe) {
            if (pipe(sub_pipe_fds) == 0) {
                child_sub_fd = 3;
            }
        }

        std::vector<std::string> args = build_ffmpeg_play_args(url, sub_idx, sub_codec, child_sub_fd);
        std::vector<const char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(a.c_str());
        argv.push_back(nullptr);

        GSubprocessLauncher* launcher = g_subprocess_launcher_new(
            static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE));
        if (child_sub_fd >= 0 && sub_pipe_fds[1] >= 0) {
            g_subprocess_launcher_take_fd(launcher, sub_pipe_fds[1], child_sub_fd);
            sub_pipe_fds[1] = -1; // Owned by launcher now
        }

        GError* err = nullptr;
        GSubprocess* sub = g_subprocess_launcher_spawnv(launcher, argv.data(), &err);
        g_object_unref(launcher);

        if (!sub) {
            if (sub_pipe_fds[0] >= 0) {
                close(sub_pipe_fds[0]);
                sub_pipe_fds[0] = -1;
            }
            {
                std::lock_guard<std::mutex> lock(mtx);
                status_message = err ? err->message : "Failed to launch ffmpeg stream transport";
            }
            if (err) g_error_free(err);
            schedule_reconnect(gen);
            return;
        }

        // If text/teletext subtitles are active, read live SRT cues from sub_pipe_fds[0]
        if (sub_pipe_fds[0] >= 0) {
            int read_fd = sub_pipe_fds[0];
            auto alive_flag = alive;
            std::thread([this, read_fd, alive_flag, gen]() {
                char buf[4096];
                std::string acc;
                auto dispatch_block = [&](const std::string& block) {
                    std::istringstream iss(block);
                    std::string line;
                    guint dur_ms = 5000;
                    std::string cue_text;
                    bool saw_timing = false;
                    while (std::getline(iss, line)) {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (!saw_timing) {
                            if (line.find("-->") != std::string::npos) {
                                dur_ms = parse_srt_cue_duration_ms(line);
                                saw_timing = true;
                            }
                            continue;
                        }
                        std::string clean = strip_subtitle_markup(line);
                        if (!clean.empty()) {
                            if (!cue_text.empty()) cue_text += "\n";
                            cue_text += clean;
                        }
                    }
                    if (!cue_text.empty() && alive_flag->load()) {
                        struct CuePayload {
                            Impl* self;
                            std::shared_ptr<std::atomic<bool>> alive_flag;
                            int gen;
                            std::string text;
                            guint dur_ms;
                        };
                        auto* cp = new CuePayload{this, alive_flag, gen, std::move(cue_text), dur_ms};
                        g_idle_add(
                            [](gpointer data) -> gboolean {
                                auto* p = static_cast<CuePayload*>(data);
                                if (p->alive_flag->load() && !p->self->user_stopped.load() &&
                                    p->gen == p->self->session_gen.load()) {
                                    p->self->show_subtitle_cue(p->text, p->dur_ms);
                                }
                                delete p;
                                return G_SOURCE_REMOVE;
                            },
                            cp);
                    }
                };

                while (true) {
                    ssize_t n = read(read_fd, buf, sizeof(buf));
                    if (n <= 0) break;
                    acc.append(buf, static_cast<size_t>(n));
                    // Normalize CRLF -> LF for clean block splitting
                    size_t cr;
                    while ((cr = acc.find("\r\n")) != std::string::npos) {
                        acc.replace(cr, 2, "\n");
                    }
                    size_t sep;
                    while ((sep = acc.find("\n\n")) != std::string::npos) {
                        std::string block = acc.substr(0, sep);
                        acc.erase(0, sep + 2);
                        dispatch_block(block);
                    }
                    if (acc.size() > 65536) {
                        acc.clear();
                    }
                }
                if (!acc.empty()) {
                    dispatch_block(acc);
                }
                close(read_fd);
            }).detach();
        }

        {
            std::lock_guard<std::mutex> lock(mtx);
            if (video_proc) {
                g_subprocess_force_exit(video_proc);
                g_object_unref(video_proc);
            }
            video_proc = static_cast<GSubprocess*>(g_object_ref(sub));
            last_frame_time.store(std::time(nullptr));
        }

        // Read ffmpeg stderr in background to discover broadcast subtitle tracks without
        // opening a second connection to the IPTV server, and keep draining until EOF.
        GInputStream* stderr_pipe = g_subprocess_get_stderr_pipe(sub);
        if (stderr_pipe) {
            g_object_ref(stderr_pipe);
            auto alive_flag = alive;
            std::thread([this, stderr_pipe, alive_flag, gen]() {
                char buf[4096];
                std::string header_buf;
                bool header_done = false;
                auto publish_tracks = [&](const std::string& text) {
                    auto tracks = StreamPlayer::parse_ffmpeg_subtitle_tracks(text);
                    if (!alive_flag->load()) return;
                    struct TracksPayload {
                        Impl* self;
                        std::shared_ptr<std::atomic<bool>> alive_flag;
                        int gen;
                        std::vector<SubtitleTrack> tracks;
                    };
                    auto* tp = new TracksPayload{this, alive_flag, gen, std::move(tracks)};
                    g_idle_add(
                        [](gpointer data) -> gboolean {
                            auto* p = static_cast<TracksPayload*>(data);
                            if (p->alive_flag->load() && !p->self->user_stopped.load() &&
                                p->gen == p->self->session_gen.load()) {
                                bool changed = false;
                                {
                                    std::lock_guard<std::mutex> lock(p->self->mtx);
                                    if (p->self->available_subtitles.size() != p->tracks.size()) {
                                        changed = true;
                                    } else {
                                        for (size_t i = 0; i < p->tracks.size(); ++i) {
                                            if (p->self->available_subtitles[i].language != p->tracks[i].language ||
                                                p->self->available_subtitles[i].title != p->tracks[i].title ||
                                                p->self->available_subtitles[i].codec != p->tracks[i].codec) {
                                                changed = true;
                                                break;
                                            }
                                        }
                                    }
                                    if (changed) {
                                        p->self->available_subtitles = p->tracks;
                                        if (p->self->selected_subtitle_index >= static_cast<int>(p->tracks.size())) {
                                            p->self->selected_subtitle_index = -1;
                                            p->self->selected_subtitle_codec.clear();
                                        }
                                    }
                                }
                                if (changed) {
                                    p->self->emit_subtitles_changed();
                                }
                            }
                            delete p;
                            return G_SOURCE_REMOVE;
                        },
                        tp);
                };

                while (true) {
                    GError* rerr = nullptr;
                    gssize n = g_input_stream_read(stderr_pipe, buf, sizeof(buf), nullptr, &rerr);
                    if (rerr) {
                        g_error_free(rerr);
                        break;
                    }
                    if (n <= 0) break;
                    if (!header_done) {
                        if (header_buf.size() < 65536) {
                            header_buf.append(buf, static_cast<size_t>(n));
                        }
                        if (header_buf.find("Stream mapping:") != std::string::npos ||
                            header_buf.find("\nOutput #") != std::string::npos ||
                            header_buf.size() >= 65536) {
                            header_done = true;
                            publish_tracks(header_buf);
                            header_buf.clear();
                            header_buf.shrink_to_fit();
                        }
                    }
                }
                if (!header_done && !header_buf.empty()) {
                    publish_tracks(header_buf);
                }
                g_object_unref(stderr_pipe);
            }).detach();
        }

        GInputStream* stdout_pipe = g_subprocess_get_stdout_pipe(sub);

        // Create empty GtkMediaFile first, realize on GdkSurface so GtkGstSink gets hardware
        // OpenGL / DMABUF context, and THEN attach the input stream.
        // Audio streaming stays ON (muted = FALSE); gain is faded via stream volume (0.0..1.0).
        media_file = GTK_MEDIA_FILE(gtk_media_file_new());
        double initial_gain = muted.load() ? 0.0 : std::clamp(user_volume.load(), 0.0, 1.0);
        apply_stream_gain(initial_gain);
        gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(media_file));

        g_signal_connect(
            media_file, "notify::prepared",
            G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                GtkMediaStream* ms = GTK_MEDIA_STREAM(obj);
                if (gtk_media_stream_is_prepared(ms) && !self->user_stopped.load()) {
                    double gain = self->muted.load() ? 0.0 : std::clamp(self->user_volume.load(), 0.0, 1.0);
                    self->apply_stream_gain(gain);
                    gtk_media_stream_play(ms);
                    self->last_frame_time.store(std::time(nullptr));
                    self->state.store(PlayerState::Playing);
                    {
                        std::lock_guard<std::mutex> lock(self->mtx);
                        self->status_message = "Playing: " + self->current_channel.name;
                    }
                    self->emit_status();
                }
            }),
            this);

        // Fired by GdkPaintable (GtkGstPaintable) on every hardware-decoded video frame
        g_signal_connect(
            media_file, "invalidate-contents",
            G_CALLBACK(+[](GdkPaintable*, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                self->last_frame_time.store(std::time(nullptr));
                self->frames_rendered.fetch_add(1);
                if (self->state.load() != PlayerState::Playing && !self->user_stopped.load()) {
                    self->state.store(PlayerState::Playing);
                    self->emit_status();
                }
            }),
            this);

        g_signal_connect(
            media_file, "notify::error",
            G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                GtkMediaStream* ms = GTK_MEDIA_STREAM(obj);
                if (gtk_media_stream_get_error(ms) && !self->user_stopped.load()) {
                    self->schedule_reconnect(self->session_gen.load());
                }
            }),
            this);

        g_signal_connect(
            media_file, "notify::ended",
            G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer data) {
                auto* self = static_cast<Impl*>(data);
                GtkMediaStream* ms = GTK_MEDIA_STREAM(obj);
                if (gtk_media_stream_get_ended(ms) && !self->user_stopped.load()) {
                    self->schedule_reconnect(self->session_gen.load());
                }
            }),
            this);

        if (picture && gtk_widget_get_realized(picture)) {
            if (GtkNative* nat = gtk_widget_get_native(picture)) {
                if (GdkSurface* surf = gtk_native_get_surface(nat)) {
                    gtk_media_stream_realize(GTK_MEDIA_STREAM(media_file), surf);
                    media_realized = true;
                }
            }
            gtk_media_file_set_input_stream(media_file, stdout_pipe);
        } else {
            // Defer set_input_stream until picture realizes so hardware GL context is created properly
            pending_stream = static_cast<GInputStream*>(g_object_ref(stdout_pipe));
        }

        // Also watch the ffmpeg subprocess itself in case the connection drops
        auto* wait_ctx = new std::pair<Impl*, int>(this, gen);
        g_subprocess_wait_async(
            sub,
            nullptr,
            +[](GObject* source, GAsyncResult* res, gpointer user_data) {
                auto* p = static_cast<std::pair<Impl*, int>*>(user_data);
                g_subprocess_wait_finish(G_SUBPROCESS(source), res, nullptr);
                Impl* self = p->first;
                int g = p->second;
                delete p;
                if (!self->user_stopped.load() && g == self->session_gen.load()) {
                    self->schedule_reconnect(g);
                }
            },
            wait_ctx);
        g_object_unref(sub);
    }

    void schedule_reconnect(int gen) {
        if (user_stopped.load() || gen != session_gen.load()) return;

        int next_gen = session_gen.fetch_add(1) + 1;

        bool allow_reconnect = true;
        int delay = 2;
        std::string ch_name;
        {
            std::lock_guard<std::mutex> lock(mtx);
            allow_reconnect = config.auto_reconnect;
            delay = std::max(1, config.reconnect_delay_seconds);
            ch_name = current_channel.name;
            if (video_proc) {
                g_subprocess_force_exit(video_proc);
                g_object_unref(video_proc);
                video_proc = nullptr;
            }
        }
        teardown_media_file();

        if (!allow_reconnect) {
            state.store(PlayerState::Error);
            {
                std::lock_guard<std::mutex> lock(mtx);
                status_message = "Stream disconnected: " + ch_name;
            }
            emit_status();
            return;
        }

        int attempt = reconnect_attempts.fetch_add(1) + 1;
        state.store(PlayerState::Reconnecting);
        {
            std::lock_guard<std::mutex> lock(mtx);
            status_message = "Stream interrupted — reconnecting to " + ch_name +
                             " (attempt #" + std::to_string(attempt) + ")...";
        }
        emit_status();

        if (reconnect_timer_id > 0) {
            g_source_remove(reconnect_timer_id);
            reconnect_timer_id = 0;
        }
        auto* timer_ctx = new std::pair<Impl*, int>(this, next_gen);
        reconnect_timer_id = g_timeout_add_seconds_full(
            G_PRIORITY_DEFAULT,
            static_cast<guint>(delay),
            [](gpointer data) -> gboolean {
                auto* p = static_cast<std::pair<Impl*, int>*>(data);
                Impl* self = p->first;
                int g = p->second;
                self->reconnect_timer_id = 0;
                if (!self->user_stopped.load() && g == self->session_gen.load()) {
                    self->spawn_ffmpeg_stream(g);
                }
                return G_SOURCE_REMOVE;
            },
            timer_ctx,
            +[](gpointer data) { delete static_cast<std::pair<Impl*, int>*>(data); });
    }

    void on_watchdog_tick() {
        PlayerState st = state.load();
        if (user_stopped.load() || (st != PlayerState::Playing && st != PlayerState::Connecting)) {
            return;
        }
        std::time_t last_f = last_frame_time.load();
        std::time_t now = std::time(nullptr);
        int timeout_sec = 10;
        {
            std::lock_guard<std::mutex> lock(mtx);
            timeout_sec = std::max(4, config.watchdog_timeout_seconds);
        }
        if (last_f > 0 && (now - last_f) >= timeout_sec) {
            schedule_reconnect(session_gen.load());
        }
    }

    void stop_internal() {
        user_stopped.store(true);
        state.store(PlayerState::Stopped);
        session_gen.fetch_add(1);

        if (reconnect_timer_id > 0) {
            g_source_remove(reconnect_timer_id);
            reconnect_timer_id = 0;
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (video_proc) {
                g_subprocess_force_exit(video_proc);
                g_object_unref(video_proc);
                video_proc = nullptr;
            }
            available_subtitles.clear();
            selected_subtitle_index = -1;
            selected_subtitle_codec.clear();
            status_message = "Playback stopped.";
        }
        teardown_media_file();
        emit_subtitles_changed();
        emit_status();
    }
};

StreamPlayer::StreamPlayer() : impl_(new Impl()) {}

StreamPlayer::~StreamPlayer() {
    delete impl_;
}

void StreamPlayer::configure(const AppConfig& cfg) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->config = cfg;
    impl_->muted.store(cfg.mute_audio);
    impl_->user_volume.store(std::clamp(cfg.volume, 0.0, 1.0));
    double target_gain = cfg.mute_audio ? 0.0 : std::clamp(cfg.volume, 0.0, 1.0);
    impl_->apply_stream_gain(target_gain);
}

void StreamPlayer::set_status_callback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->status_cb = std::move(cb);
}

void StreamPlayer::set_fullscreen_toggle_callback(FullscreenToggleCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->fullscreen_cb = std::move(cb);
}

void StreamPlayer::set_subtitles_changed_callback(SubtitlesChangedCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->subtitles_cb = std::move(cb);
}

std::vector<SubtitleTrack> StreamPlayer::available_subtitles() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->available_subtitles;
}

int StreamPlayer::selected_subtitle_track() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->selected_subtitle_index;
}

void StreamPlayer::select_subtitle_track(int subtitle_index) {
    bool should_restart = false;
    std::string sub_label = "Off";
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        if (subtitle_index < -1 || subtitle_index >= static_cast<int>(impl_->available_subtitles.size())) {
            return;
        }
        if (impl_->selected_subtitle_index == subtitle_index) {
            return;
        }
        impl_->selected_subtitle_index = subtitle_index;
        if (subtitle_index >= 0) {
            impl_->selected_subtitle_codec = impl_->available_subtitles[subtitle_index].codec;
            sub_label = impl_->available_subtitles[subtitle_index].display_label();
        } else {
            impl_->selected_subtitle_codec.clear();
        }
        if (!impl_->user_stopped.load() && !impl_->current_channel.stream_url.empty()) {
            should_restart = true;
            impl_->status_message = "Switching subtitles (" + sub_label + ")...";
        }
    }

    impl_->emit_subtitles_changed();

    if (should_restart) {
        int gen = impl_->session_gen.fetch_add(1) + 1;
        if (impl_->reconnect_timer_id > 0) {
            g_source_remove(impl_->reconnect_timer_id);
            impl_->reconnect_timer_id = 0;
        }
        {
            std::lock_guard<std::mutex> lock(impl_->mtx);
            if (impl_->video_proc) {
                g_subprocess_force_exit(impl_->video_proc);
                g_object_unref(impl_->video_proc);
                impl_->video_proc = nullptr;
            }
        }
        impl_->teardown_media_file();
        impl_->last_frame_time.store(std::time(nullptr));
        impl_->state.store(PlayerState::Connecting);
        impl_->emit_status();
        impl_->spawn_ffmpeg_stream(gen);
    }
}

GtkWidget* StreamPlayer::widget() const {
    return impl_->overlay;
}

void StreamPlayer::play_channel(const Channel& channel) {
    if (channel.stream_url.empty()) return;

    impl_->stop_internal();

    int gen = impl_->session_gen.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        impl_->current_channel = channel;
        impl_->status_message = "Connecting to " + channel.name + "...";
    }
    impl_->user_stopped.store(false);
    impl_->reconnect_attempts.store(0);
    impl_->frames_rendered.store(0);
    impl_->last_frame_time.store(std::time(nullptr));
    impl_->state.store(PlayerState::Connecting);

    impl_->emit_status();
    impl_->spawn_ffmpeg_stream(gen);
}

void StreamPlayer::stop() {
    impl_->stop_internal();
}

void StreamPlayer::set_muted(bool muted) {
    impl_->muted.store(muted);
    double target_gain = muted ? 0.0 : std::clamp(impl_->user_volume.load(), 0.0, 1.0);
    impl_->start_gain_fade(target_gain);
}

bool StreamPlayer::is_muted() const {
    return impl_->muted.load();
}

void StreamPlayer::set_volume(double volume) {
    double clamped = std::clamp(volume, 0.0, 1.0);
    impl_->user_volume.store(clamped);
    if (impl_->fade_timer_id > 0) {
        g_source_remove(impl_->fade_timer_id);
        impl_->fade_timer_id = 0;
    }
    if (clamped > 0.0) {
        impl_->muted.store(false);
    }
    impl_->apply_stream_gain(impl_->muted.load() ? 0.0 : clamped);
}

double StreamPlayer::volume() const {
    return impl_->user_volume.load();
}

void StreamPlayer::set_fullscreen_active(bool fullscreen) {
    if (impl_->offload) {
        // In Wayland/Mutter, hardware direct scanout (graphics offload) on a fullscreen
        // surface can cause Wayland compositor shell panels (like window-list or top panel)
        // to lose tracking or become occluded. We dynamically disable offload during fullscreen
        // and re-enable it when exiting fullscreen.
        gtk_graphics_offload_set_enabled(
            GTK_GRAPHICS_OFFLOAD(impl_->offload),
            fullscreen ? GTK_GRAPHICS_OFFLOAD_DISABLED : GTK_GRAPHICS_OFFLOAD_ENABLED);
    }
}

PlayerStatus StreamPlayer::current_status() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->snapshot_locked();
}

} // namespace iptv
