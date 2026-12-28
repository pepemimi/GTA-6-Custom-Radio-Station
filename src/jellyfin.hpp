// jellyfin.hpp -- music from a Jellyfin server on the Custom station.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "server_music.hpp"

namespace fm {

struct JellyfinConfig {
    std::wstring dir;
    std::string server;
    std::string api_key;
    std::string user;
    bool library = true;
    std::vector<std::string> playlists;
    std::vector<std::string> parent_ids;
    std::vector<std::string> genres;
    int limit = 0;
    int cache_mb = 2048;

    bool on() const { return !server.empty() && !api_key.empty(); }
};

extern const char kDefaultJellyfinTxt[];
JellyfinConfig jellyfin_parse(const std::string& text);

struct JellyfinSource {
    enum Kind { library, playlist, all_playlists, parent, genre } kind;
    std::string name;
    std::string key;
};
std::vector<JellyfinSource> jellyfin_sources(const JellyfinConfig& cfg);

void jellyfin_start(LogFn log, const JellyfinConfig& cfg, std::vector<JellyfinSource> wanted,
                   std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list);
void jellyfin_stop();
SongCache& jellyfin_songs();

} // namespace fm
