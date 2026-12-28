// jellyfin.cpp -- Jellyfin catalog and song downloads.
#include "jellyfin.hpp"
#include "json_lite.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace fm {

const char kDefaultJellyfinTxt[] =
    "# GTA6 Custom Radio - Jellyfin\n"
    "#\n"
    "# Set server= and api_key=, then restart the game.\n"
    "# Create an API key in Jellyfin Dashboard > API Keys. Keep this file private.\n"
    "# HTTP sends the key in cleartext. Use https outside a trusted local network;\n"
    "# Windows must trust the server certificate.\n"
    "#\n"
    "# Optional: user= selects a Jellyfin username (otherwise the first user is used).\n"
    "# Select sources below: library=1, playlist=Name or playlist=* for every playlist.\n"
    "# parent_id= and genre= add matching sources; these keys may be repeated.\n"
    "# limit=0 loads all tracks (the server list is capped at 100000); cache_mb limits cache\\jellyfin.\n"
    "\n"
    "server=\n"
    "api_key=\n"
    "user=\n"
    "library=1\n"
    "limit=0\n"
    "cache_mb=2048\n";

namespace {

using json::Json;
using json::JsonParser;
using server::lower;
using server::url_encode;
using server::widen;

constexpr size_t kPageSize = 500;
constexpr size_t kMaxTracks = 100000;

LogFn g_log = nullptr;
JellyfinConfig g_cfg;
std::atomic<bool> g_quit{false};
std::thread g_lister;
std::string g_user_id;
std::mutex g_info_mu;
struct TrackInfo {
    std::string media_source;
    std::string extension;
    std::string title;
};
std::map<std::string, TrackInfo> g_info;

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string trim(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string clean_server(std::string s)
{
    s = trim(s);
    if (s.empty()) return {};
    if (s.find("://") == std::string::npos) s = "http://" + s;
    const size_t scheme = s.find("://");
    const std::string proto = lower(s.substr(0, scheme));
    if (proto != "http" && proto != "https") return {};
    const size_t host = scheme + 3;
    const size_t end = s.find_first_of("/?#", host);
    const size_t authority_end = end == std::string::npos ? s.size() : end;
    const size_t at = s.rfind('@', authority_end);
    if (at != std::string::npos && at >= host) s.erase(host, at + 1 - host);
    const size_t suffix = s.find_first_of("?#", host);
    if (suffix != std::string::npos) s.resize(suffix);
    while (s.size() > host && s.back() == '/') s.pop_back();
    if (s.size() <= host || s.find_first_of(" \t\r\n\\") != std::string::npos) return {};
    return s;
}

bool valid_id(const std::string& s)
{
    return !s.empty() && s.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") == std::string::npos;
}

std::string text(const Json& j, const char* key)
{
    const Json* v = j.get(key);
    if (!v) return {};
    if (v->kind == Json::Str) return v->str;
    if (v->kind == Json::Num) {
        char b[32];
        snprintf(b, sizeof b, "%.0f", v->num);
        return b;
    }
    return {};
}

std::string extension_for(std::string container, std::string codec)
{
    container = lower(container);
    codec = lower(codec);
    if (container == "mp3") return ".mp3";
    if (container == "flac") return ".flac";
    if (container == "ogg") return codec == "vorbis" || codec.empty() ? ".ogg" : "";
    if (container == "wav") return ".wav";
    if (container == "mp4" || container == "m4a" || container == "m4b" || container == "mov") return ".m4a";
    if (container == "aac") return ".aac";
    if (container == "asf" || container == "wma") return ".wma";
    return {};
}

TrackInfo track_info(const Json& item, const std::string& title)
{
    TrackInfo info;
    info.title = title;
    const Json* media_sources = item.get("MediaSources");
    if (!media_sources || media_sources->kind != Json::Arr) return info;

    for (const Json& media : media_sources->arr) {
        if (media.kind != Json::Obj) continue;
        const std::string id = media.s("Id");
        const Json* streams = media.get("MediaStreams");
        std::string codec;
        int channels = 0;
        if (streams && streams->kind == Json::Arr) {
            for (const Json& stream : streams->arr) {
                if (stream.kind != Json::Obj || stream.s("Type") != "Audio") continue;
                codec = stream.s("Codec");
                channels = (int)stream.n("Channels");
                break;
            }
        }
        const std::string ext = extension_for(media.s("Container"), codec);
        if (!valid_id(id) || ext.empty() || channels < 1 || channels > 2) continue;
        info.media_source = id;
        info.extension = ext;
        return info;
    }
    return info;
}

unsigned long http_get(const std::string& url, std::string* body, const std::wstring& file = {})
{
    server::Get get;
    get.url = url;
    get.agent = L"GTA6CustomRadio-Jellyfin/1.0";
    get.headers = L"X-Emby-Token: " + widen(g_cfg.api_key) + L"\r\n";
    get.quit = &g_quit;
    return server::http_get(get, body, file);
}

bool get_json(const std::string& path, Json& root, unsigned long* status = nullptr)
{
    std::string body;
    const unsigned long st = http_get(g_cfg.server + path, &body);
    if (status) *status = st;
    if (st != 200) {
        if (!g_quit) L("jellyfin: request %s failed (HTTP %lu)", path.c_str(), st);
        return false;
    }
    JsonParser ps{body.data(), body.data() + body.size()};
    if (!ps.value(root)) {
        L("jellyfin: invalid JSON response from %s", path.c_str());
        return false;
    }
    return true;
}

bool tracks_page(const std::string& filter, size_t start, std::vector<YtTrack>& out, size_t& total, size_t& received)
{
    const size_t cap = g_cfg.limit > 0 ? std::min<size_t>((size_t)g_cfg.limit, kMaxTracks) : kMaxTracks;
    if (start >= cap) return true;
    const size_t limit = std::min(kPageSize, cap - start);
    std::string path = "/Users/" + g_user_id +
        "/Items?IncludeItemTypes=Audio&Recursive=true&Fields=AlbumArtist,MediaSources&StartIndex=" +
        std::to_string(start) + "&Limit=" + std::to_string(limit) + filter;
    if (filter.empty())
        path += "&SortBy=AlbumArtist,Album,ParentIndexNumber,IndexNumber,SortName";

    Json root;
    if (!get_json(path, root)) return false;
    const Json* items = root.get("Items");
    if (!items || items->kind != Json::Arr) {
        L("jellyfin: response for %s has no item list", path.c_str());
        return false;
    }
    received = items->arr.size();
    const Json* count = root.get("TotalRecordCount");
    if (count && count->kind == Json::Num && count->num >= 0)
        total = count->num >= (double)kMaxTracks ? kMaxTracks : (size_t)count->num;
    else
        total = start + received;

    for (const Json& item : items->arr) {
        if (g_quit) return false;
        if (out.size() >= cap) break;
        const std::string id = text(item, "Id");
        if (item.kind != Json::Obj || !valid_id(id)) continue;
        YtTrack track;
        track.id = "jellyfin-" + id;
        track.title = item.s("Name");
        track.artist = item.s("AlbumArtist");
        if (track.artist.empty()) {
            if (const Json* artists = item.get("Artists"); artists && artists->kind == Json::Arr &&
                !artists->arr.empty() && artists->arr.front().kind == Json::Str)
                track.artist = artists->arr.front().str;
        }
        if (const Json* ticks = item.get("RunTimeTicks"); ticks && ticks->kind == Json::Num)
            track.duration = ticks->num / 10000000.0;
        if (track.title.empty()) track.title = id;
        {
            std::lock_guard<std::mutex> lk(g_info_mu);
            g_info[track.id] = track_info(item, track.artist.empty() ? track.title : track.artist + " - " + track.title);
        }
        out.push_back(std::move(track));
    }
    return true;
}

std::vector<YtTrack> tracks_for(const std::string& filter)
{
    std::vector<YtTrack> out;
    size_t total = 0;
    const size_t cap = g_cfg.limit > 0 ? std::min<size_t>((size_t)g_cfg.limit, kMaxTracks) : kMaxTracks;
    for (size_t start = 0; start < kMaxTracks && !g_quit;) {
        size_t received = 0;
        if (!tracks_page(filter, start, out, total, received)) return {};
        if (!received || start + received >= total || start + received >= cap) break;
        start += received;
    }
    return out;
}

struct Playlist { std::string id, name; };

std::vector<Playlist> playlists()
{
    std::vector<Playlist> out;
    size_t start = 0;
    while (start < 10000 && !g_quit) {
        const size_t limit = std::min<size_t>(kPageSize, 10000 - start);
        const std::string path = "/Users/" + g_user_id +
            "/Items?IncludeItemTypes=Playlist&Recursive=true&StartIndex=" + std::to_string(start) +
            "&Limit=" + std::to_string(limit);
        Json root;
        if (!get_json(path, root)) return {};
        const Json* items = root.get("Items");
        if (!items || items->kind != Json::Arr) {
            L("jellyfin: response for %s has no playlist list", path.c_str());
            return {};
        }
        for (const Json& item : items->arr) {
            const std::string id = text(item, "Id");
            if (item.kind == Json::Obj && valid_id(id) && !item.s("Name").empty())
                out.push_back({id, item.s("Name")});
        }
        if (items->arr.size() < limit) break;
        start += items->arr.size();
    }
    return out;
}

bool connect_user(bool first)
{
    Json root;
    unsigned long status = 0;
    if (!get_json("/Users", root, &status)) {
        if (first) {
            if (status == 401 || status == 403)
                L("jellyfin: the server refused the API key (HTTP %lu); check api_key= in jellyfin.txt", status);
            else if (status)
                L("jellyfin: the server answered HTTP %lu; trying again every 30 s", status);
            else
                L("jellyfin: can't reach the server at %s; trying again every 30 s", g_cfg.server.c_str());
        }
        return false;
    }
    if (root.kind != Json::Arr) {
        if (first) L("jellyfin: the server returned an invalid user list");
        return false;
    }
    for (const Json& user : root.arr) {
        if (user.kind != Json::Obj) continue;
        const std::string id = user.s("Id"), name = user.s("Name");
        if (!valid_id(id)) continue;
        if (g_cfg.user.empty() || lower(name) == lower(g_cfg.user) || id == g_cfg.user) {
            g_user_id = id;
            L("jellyfin: connected to the server");
            return true;
        }
    }
    if (first) L("jellyfin: the configured user was not found on the server");
    return false;
}

void lister(std::vector<JellyfinSource> wanted,
            const std::function<void(int, std::string, std::vector<YtTrack>, std::string)>& on_list)
{
    bool first = true;
    while (!g_quit && !connect_user(first)) {
        first = false;
        for (int i = 0; i < 300 && !g_quit; ++i) Sleep(100);
    }
    if (g_quit) return;

    std::vector<Playlist> all;
    bool got_playlists = false;
    std::set<std::string> named;
    for (const auto& source : wanted)
        if (source.kind == JellyfinSource::playlist) named.insert(lower(source.name));

    for (size_t i = 0; i < wanted.size() && !g_quit; ++i) {
        const JellyfinSource& source = wanted[i];
        if (source.kind == JellyfinSource::all_playlists || source.kind == JellyfinSource::playlist) {
            if (!got_playlists) {
                all = playlists();
                got_playlists = true;
                L("jellyfin: %zu playlist(s) on the server", all.size());
            }
            if (source.kind == JellyfinSource::all_playlists) {
                for (const Playlist& p : all) {
                    if (g_quit || named.count(lower(p.name))) continue;
                    auto tracks = tracks_for("&ParentId=" + p.id);
                    if (!tracks.empty()) on_list(-1, p.name, std::move(tracks), "playlist:" + p.id);
                }
                continue;
            }
            const auto found = std::find_if(all.begin(), all.end(), [&](const Playlist& p) {
                return lower(p.name) == lower(source.name);
            });
            if (found == all.end()) {
                L("jellyfin: playlist '%s' was not found", source.name.c_str());
                on_list((int)i, source.name, {}, {});
                continue;
            }
            auto tracks = tracks_for("&ParentId=" + found->id);
            L("jellyfin: playlist '%s': %zu song(s)", found->name.c_str(), tracks.size());
            on_list((int)i, source.name, std::move(tracks), "playlist:" + found->id);
        } else {
            std::string filter;
            std::string key = source.key;
            if (source.kind == JellyfinSource::parent) filter = "&ParentId=" + url_encode(source.key.substr(7));
            else if (source.kind == JellyfinSource::genre) filter = "&Genres=" + url_encode(source.key.substr(6));
            auto tracks = tracks_for(filter);
            L("jellyfin: %s: %zu song(s)", source.name.c_str(), tracks.size());
            on_list((int)i, source.name, std::move(tracks), std::move(key));
        }
    }
}

std::string fetch(const std::string& id, const std::wstring& file)
{
    if (id.rfind("jellyfin-", 0) != 0 || !valid_id(id.substr(9))) return {};
    TrackInfo info;
    {
        std::lock_guard<std::mutex> lk(g_info_mu);
        const auto it = g_info.find(id);
        if (it != g_info.end()) info = it->second;
    }
    if (info.title.empty()) info.title = id;
    const ULONGLONG start = GetTickCount64();
    unsigned long status = 0;
    std::string extension = info.extension;
    if (!info.media_source.empty()) {
        const std::string path = "/Audio/" + id.substr(9) + "/stream?static=true&mediaSourceId=" +
            url_encode(info.media_source) + "&UserId=" + g_user_id;
        status = http_get(g_cfg.server + path, nullptr, file);
        if (status == 200) {
            L("jellyfin: got %s (%s, %.1f s)", info.title.c_str(), extension.c_str() + 1,
              (GetTickCount64() - start) / 1000.0);
            return extension;
        }
        if (g_quit || status == 0 || status == 401 || status == 403) {
            if (!g_quit) L("jellyfin: couldn't get %s from the server (HTTP %lu)", info.title.c_str(), status);
            return {};
        }
        L("jellyfin: direct stream unavailable for %s (HTTP %lu); trying MP3", info.title.c_str(), status);
    }
    extension = ".mp3";
    const std::string path = "/Audio/" + id.substr(9) +
        "/stream?static=false&container=mp3&audioCodec=mp3&audioBitRate=320000&maxAudioChannels=2&UserId=" + g_user_id;
    status = http_get(g_cfg.server + path, nullptr, file);
    if (status == 200) {
        L("jellyfin: got %s (mp3, %.1f s)", info.title.c_str(),
          (GetTickCount64() - start) / 1000.0);
        return extension;
    }
    if (!g_quit) L("jellyfin: couldn't get %s from the server (HTTP %lu)", info.title.c_str(), status);
    return {};
}

} // namespace

JellyfinConfig jellyfin_parse(const std::string& text)
{
    JellyfinConfig cfg;
    bool playlists_set = false;
    for (size_t pos = 0; pos < text.size();) {
        const size_t end = std::min(text.find('\n', pos), text.size());
        const std::string line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        std::string value = trim(line.substr(eq + 1));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        if (key == "server") cfg.server = clean_server(value);
        else if (key == "api_key" || key == "token") cfg.api_key = value;
        else if (key == "user") cfg.user = value;
        else if (key == "library") cfg.library = atoi(value.c_str()) != 0;
        else if (key == "limit") cfg.limit = std::max(0, atoi(value.c_str()));
        else if (key == "cache_mb") cfg.cache_mb = atoi(value.c_str());
        else if (key == "playlist") {
            if (!playlists_set) cfg.playlists.clear();
            playlists_set = true;
            if (!value.empty() && std::find(cfg.playlists.begin(), cfg.playlists.end(), value) == cfg.playlists.end())
                cfg.playlists.push_back(std::move(value));
        } else if (key == "parent_id" && !value.empty() &&
                   std::find(cfg.parent_ids.begin(), cfg.parent_ids.end(), value) == cfg.parent_ids.end()) {
            cfg.parent_ids.push_back(std::move(value));
        } else if (key == "genre" && !value.empty() &&
                   std::find(cfg.genres.begin(), cfg.genres.end(), value) == cfg.genres.end()) {
            cfg.genres.push_back(std::move(value));
        }
    }
    if (cfg.api_key.find_first_of("\r\n") != std::string::npos) cfg.api_key.clear();
    return cfg;
}

std::vector<JellyfinSource> jellyfin_sources(const JellyfinConfig& cfg)
{
    std::vector<JellyfinSource> out;
    if (cfg.library) out.push_back({JellyfinSource::library, "Jellyfin Library", "library"});
    for (const auto& playlist : cfg.playlists) {
        out.push_back({playlist == "*" ? JellyfinSource::all_playlists : JellyfinSource::playlist,
                       playlist == "*" ? "Jellyfin Playlists" : playlist,
                       playlist == "*" ? "*" : "name:" + playlist});
    }
    for (const auto& id : cfg.parent_ids)
        out.push_back({JellyfinSource::parent, "Jellyfin Folder " + id, "parent:" + id});
    for (const auto& genre : cfg.genres)
        out.push_back({JellyfinSource::genre, "Jellyfin " + genre, "genre:" + genre});
    return out;
}

void jellyfin_start(LogFn log, const JellyfinConfig& cfg, std::vector<JellyfinSource> wanted,
                    std::function<void(int, std::string, std::vector<YtTrack>, std::string)> on_list)
{
    g_log = log;
    g_cfg = cfg;
    while (!g_cfg.server.empty() && g_cfg.server.back() == '/') g_cfg.server.pop_back();
    g_user_id.clear();
    g_quit = false;
    {
        std::lock_guard<std::mutex> lk(g_info_mu);
        g_info.clear();
    }
    CreateDirectoryW((cfg.dir + L"\\cache").c_str(), nullptr);
    L("jellyfin: server %s, %zu source(s) asked for in jellyfin.txt", g_cfg.server.c_str(), wanted.size());
    jellyfin_songs().start(log, cfg.dir + L"\\cache\\jellyfin", cfg.cache_mb, fetch);
    g_lister = std::thread([wanted = std::move(wanted), on_list = std::move(on_list)] {
        try { lister(wanted, on_list); }
        catch (...) { L("jellyfin: couldn't read the server's music (out of memory?)"); }
    });
}

void jellyfin_stop()
{
    g_quit = true;
    if (g_lister.joinable()) g_lister.join();
    jellyfin_songs().stop();
}

SongCache& jellyfin_songs()
{
    static SongCache songs("jellyfin-");
    return songs;
}

} // namespace fm
