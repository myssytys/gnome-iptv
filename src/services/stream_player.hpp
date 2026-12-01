#pragma once

#include "models/types.hpp"

#include <gtk/gtk.h>
#include <cstdint>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace iptv {

enum class PlayerState {
    Stopped,
    Connecting,
    Playing,
    Reconnecting,
    Error
};

struct SubtitleTrack {
    int subtitle_index = 0;       // 0-based index among subtitle streams (for -map 0:s:<idx>)
    int stream_index = 0;         // Absolute FFmpeg stream index (e.g. 2 for Stream #0:2)
    std::string language;         // ISO 639 code if present (e.g. "fin", "swe", "eng")
    std::string title;            // Optional metadata title
    std::string codec;            // e.g. "dvb_subtitle", "subrip", "webvtt", "dvb_teletext"
    bool hearing_impaired = false;

    std::string display_label() const;
};

struct PlayerStatus {
    PlayerState state = PlayerState::Stopped;
    Channel channel;
    int reconnect_attempts = 0;
    uint64_t frames_rendered = 0;
    std::string message;
};

class StreamPlayer {
public:
    using StatusCallback = std::function<void(const PlayerStatus&)>;
    using FullscreenToggleCallback = std::function<void()>;
    using SubtitlesChangedCallback = std::function<void(const std::vector<SubtitleTrack>&, int selected_index)>;

    StreamPlayer();
    ~StreamPlayer();

    void configure(const AppConfig& cfg);
    void set_status_callback(StatusCallback cb);
    void set_fullscreen_toggle_callback(FullscreenToggleCallback cb);
    void set_subtitles_changed_callback(SubtitlesChangedCallback cb);

    // Returns the GTK widget containing the video surface
    GtkWidget* widget() const;

    void play_channel(const Channel& channel);
    void stop();
    void set_muted(bool muted);
    bool is_muted() const;
    void set_volume(double volume);
    double volume() const;
    void set_fullscreen_active(bool fullscreen);

    // Subtitle track selection (-1 = Off, 0..N-1 = subtitle track index)
    std::vector<SubtitleTrack> available_subtitles() const;
    int selected_subtitle_track() const;
    void select_subtitle_track(int subtitle_index);

    PlayerStatus current_status() const;

    static std::vector<SubtitleTrack> parse_ffmpeg_subtitle_tracks(const std::string& ffmpeg_stderr);
    static bool is_bitmap_subtitle_codec(const std::string& codec);

    static std::vector<std::string> build_ffmpeg_play_args(
        const std::string& stream_url,
        int subtitle_index = -1,
        const std::string& subtitle_codec = "",
        int text_subtitle_pipe_fd = -1);

private:
    struct Impl;
    Impl* impl_;
};

} // namespace iptv
