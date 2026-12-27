#pragma once
#include "config.hpp"
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace d2x {

struct LinuxWindowInfo {
    std::string id;         // e.g. "win_123456"
    uint64_t windowId = 0;
    std::string title;
    std::string process;
    std::string desktopId;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int csdLeft = 0;
    int csdTop = 0;
    int csdRight = 0;
    int csdBottom = 0;
    int bufWidth = 0;
    int bufHeight = 0;
    bool minimized = false;
    bool resizable = true;
    bool focused = false;
};

struct LinuxPinnedApp {
    std::string appId;
    std::string name;
    std::string wmClass;
    std::string iconName;
};

namespace detail_apps {

inline std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline uint64_t jsonGetUint64(const std::string& obj, const std::string& key, uint64_t defVal = 0) {
    std::string needle = "\"" + key + "\"";
    size_t pos = obj.find(needle);
    if (pos == std::string::npos) return defVal;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return defVal;
    ++pos;
    while (pos < obj.size() && (obj[pos] == ' ' || obj[pos] == '\t' || obj[pos] == '\r' || obj[pos] == '\n')) ++pos;
    if (pos >= obj.size() || !std::isdigit(static_cast<unsigned char>(obj[pos]))) return defVal;
    uint64_t val = 0;
    while (pos < obj.size() && std::isdigit(static_cast<unsigned char>(obj[pos]))) {
        val = val * 10ULL + static_cast<uint64_t>(obj[pos] - '0');
        ++pos;
    }
    return val;
}

inline std::string unescapeJsonSegment(const std::string& s, size_t startQuotePos, size_t& outEndPos) {
    std::string out;
    size_t i = startQuotePos + 1;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') {
            outEndPos = i;
            return out;
        }
        if (c == '\\' && i < s.size()) {
            char esc = s[i++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (i + 4 <= s.size()) {
                        unsigned code = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s[i++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                        }
                        if (code < 0x80) out.push_back(static_cast<char>(code));
                        else if (code < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                    }
                    break;
                default: out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    outEndPos = s.size();
    return out;
}

inline std::vector<std::string> extractJsonObjectArray(const std::string& json, const std::string& key) {
    std::vector<std::string> objs;
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return objs;
    pos = json.find('[', pos + needle.size());
    if (pos == std::string::npos) return objs;
    ++pos;
    bool inStr = false;
    bool esc = false;
    int depth = 0;
    size_t objStart = std::string::npos;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (inStr) {
            if (esc) { esc = false; continue; }
            if (c == '\\') { esc = true; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{') {
            if (depth == 0) objStart = i;
            ++depth;
        } else if (c == '}') {
            if (depth > 0) {
                --depth;
                if (depth == 0 && objStart != std::string::npos) {
                    objs.push_back(json.substr(objStart, i - objStart + 1));
                    objStart = std::string::npos;
                }
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return objs;
}

inline GDesktopAppInfo* openDesktopAppInfo(const std::string& desktopId) {
    if (desktopId.empty()) return nullptr;
    if (GDesktopAppInfo* info = g_desktop_app_info_new(desktopId.c_str())) {
        return info;
    }
    std::string snapPath = "/var/lib/snapd/desktop/applications/" + desktopId;
    if (std::filesystem::exists(snapPath)) {
        if (GDesktopAppInfo* info = g_desktop_app_info_new_from_filename(snapPath.c_str())) {
            return info;
        }
    }
    if (desktopId.find(".desktop") == std::string::npos) {
        std::string withExt = desktopId + ".desktop";
        if (GDesktopAppInfo* info = g_desktop_app_info_new(withExt.c_str())) {
            return info;
        }
        std::string snapExt = "/var/lib/snapd/desktop/applications/" + withExt;
        if (std::filesystem::exists(snapExt)) {
            if (GDesktopAppInfo* info = g_desktop_app_info_new_from_filename(snapExt.c_str())) {
                return info;
            }
        }
    }
    return nullptr;
}

inline std::vector<uint8_t> readFileLimited(const std::filesystem::path& p, size_t maxBytes = 2ULL * 1024 * 1024) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return {};
    auto sz = std::filesystem::file_size(p, ec);
    if (ec || sz == 0 || sz > maxBytes) return {};
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz))) return {};
    return buf;
}

inline std::filesystem::path findIconPngByName(const std::string& iconName, int preferredSize) {
    if (iconName.empty()) return {};
    std::error_code ec;
    if (iconName[0] == '/') {
        std::filesystem::path direct(iconName);
        if (direct.extension() == ".png" && std::filesystem::is_regular_file(direct, ec)) {
            return direct;
        }
    }
    static const char* kThemes[] = {"Yaru", "hicolor", "Adwaita"};
    std::vector<std::string> sizes;
    if (preferredSize >= 128) sizes = {"128x128", "256x256", "64x64", "48x48"};
    else if (preferredSize <= 48) sizes = {"48x48", "64x64", "128x128", "256x256"};
    else sizes = {"64x64", "128x128", "48x48", "256x256"};

    for (const char* theme : kThemes) {
        for (const auto& sz : sizes) {
            std::filesystem::path cand = std::filesystem::path("/usr/share/icons") / theme / sz / "apps" / (iconName + ".png");
            if (std::filesystem::is_regular_file(cand, ec)) return cand;
        }
    }
    std::filesystem::path pixmap = std::filesystem::path("/usr/share/pixmaps") / (iconName + ".png");
    if (std::filesystem::is_regular_file(pixmap, ec)) return pixmap;
    if (iconName.size() > 4 && iconName.substr(iconName.size() - 4) == ".png") {
        std::filesystem::path pixDirect = std::filesystem::path("/usr/share/pixmaps") / iconName;
        if (std::filesystem::is_regular_file(pixDirect, ec)) return pixDirect;
    }
    return {};
}

} // namespace detail_apps

inline bool parseShellBridgeWindowsJson(
    const std::string& json,
    std::vector<LinuxWindowInfo>& outWindows,
    std::string& outFgId
) {
    outWindows.clear();
    outFgId = jsonGetString(json, "foreground_window_id", "");
    auto objs = detail_apps::extractJsonObjectArray(json, "windows");
    for (const auto& obj : objs) {
        LinuxWindowInfo w;
        w.windowId = detail_apps::jsonGetUint64(obj, "window_id", 0);
        w.id = jsonGetString(obj, "id", "");
        if (w.id.empty() && w.windowId != 0) {
            w.id = "win_" + std::to_string(w.windowId);
        }
        if (w.id.empty() || w.windowId == 0) continue;
        w.title = jsonGetString(obj, "title", "Window");
        w.process = jsonGetString(obj, "process", "");
        w.desktopId = jsonGetString(obj, "desktop_id", "");
        w.x = jsonGetInt(obj, "x", 0);
        w.y = jsonGetInt(obj, "y", 0);
        w.width = jsonGetInt(obj, "width", 0);
        w.height = jsonGetInt(obj, "height", 0);
        w.csdLeft = std::max(0, jsonGetInt(obj, "csd_left", 0));
        w.csdTop = std::max(0, jsonGetInt(obj, "csd_top", 0));
        w.csdRight = std::max(0, jsonGetInt(obj, "csd_right", 0));
        w.csdBottom = std::max(0, jsonGetInt(obj, "csd_bottom", 0));
        w.bufWidth = jsonGetInt(obj, "buf_width", 0);
        w.bufHeight = jsonGetInt(obj, "buf_height", 0);
        if (w.bufWidth <= 0) w.bufWidth = w.width;
        if (w.bufHeight <= 0) w.bufHeight = w.height;
        w.minimized = jsonGetBool(obj, "minimized", false);
        w.resizable = jsonGetBool(obj, "resizable", true);
        w.focused = jsonGetBool(obj, "focused", false);
        outWindows.push_back(std::move(w));
    }
    if (outFgId.empty() && !outWindows.empty()) {
        outFgId = outWindows.front().id;
    }
    return json.find("\"windows\"") != std::string::npos;
}

inline std::vector<LinuxPinnedApp> enumerateGnomeFavoriteApps() {
    static std::mutex cacheMu;
    static std::vector<LinuxPinnedApp> cached;
    static uint64_t cachedAtUs = 0;

    uint64_t now = monotonicUs();
    {
        std::lock_guard<std::mutex> lk(cacheMu);
        if (!cached.empty() && (now - cachedAtUs) < 10000000ULL) {
            return cached;
        }
    }

    std::vector<LinuxPinnedApp> out;
    std::unordered_set<std::string> seen;

    GSettingsSchemaSource* src = g_settings_schema_source_get_default();
    if (!src) return out;
    GSettingsSchema* schema = g_settings_schema_source_lookup(src, "org.gnome.shell", TRUE);
    if (!schema) return out;
    gboolean hasKey = g_settings_schema_has_key(schema, "favorite-apps");
    g_settings_schema_unref(schema);
    if (!hasKey) return out;

    GSettings* settings = g_settings_new("org.gnome.shell");
    if (!settings) return out;
    gchar** favs = g_settings_get_strv(settings, "favorite-apps");
    if (favs) {
        for (int i = 0; favs[i] != nullptr; ++i) {
            std::string desktopId = favs[i];
            if (desktopId.empty()) continue;
            std::string key = detail_apps::toLowerCopy(desktopId);
            if (seen.count(key)) continue;

            GDesktopAppInfo* info = detail_apps::openDesktopAppInfo(desktopId);
            if (!info) continue;
            const char* nameC = g_app_info_get_name(G_APP_INFO(info));
            const char* wmC = g_desktop_app_info_get_startup_wm_class(info);
            std::string iconName;
            if (GIcon* icon = g_app_info_get_icon(G_APP_INFO(info))) {
                gchar* iconStr = g_icon_to_string(icon);
                if (iconStr) {
                    iconName = iconStr;
                    g_free(iconStr);
                }
            }
            LinuxPinnedApp app;
            app.appId = desktopId;
            app.name = (nameC && *nameC) ? nameC : desktopId;
            app.wmClass = (wmC && *wmC) ? wmC : "";
            app.iconName = std::move(iconName);
            g_object_unref(info);
            seen.insert(key);
            out.push_back(std::move(app));
        }
        g_strfreev(favs);
    }
    g_object_unref(settings);

    {
        std::lock_guard<std::mutex> lk(cacheMu);
        cached = out;
        cachedAtUs = now;
    }
    return out;
}

inline std::vector<uint8_t> resolveDesktopIconPng(
    const std::string& desktopId,
    const std::string& wmClassOrName,
    int sizePx
) {
    int targetPx = std::clamp(sizePx > 0 ? sizePx : 64, 32, 256);
    std::string iconName;

    if (!desktopId.empty()) {
        if (GDesktopAppInfo* info = detail_apps::openDesktopAppInfo(desktopId)) {
            if (GIcon* icon = g_app_info_get_icon(G_APP_INFO(info))) {
                gchar* s = g_icon_to_string(icon);
                if (s) {
                    iconName = s;
                    g_free(s);
                }
            }
            g_object_unref(info);
        }
    }
    if (iconName.empty() && !wmClassOrName.empty()) {
        iconName = detail_apps::toLowerCopy(wmClassOrName);
    }
    if (iconName.empty()) return {};

    // GIcon string may contain space-separated fallback names from GThemedIcon
    std::istringstream iss(iconName);
    std::string token;
    while (iss >> token) {
        auto p = detail_apps::findIconPngByName(token, targetPx);
        if (!p.empty()) {
            auto bytes = detail_apps::readFileLimited(p);
            if (!bytes.empty()) return bytes;
        }
    }
    if (!wmClassOrName.empty()) {
        auto p = detail_apps::findIconPngByName(detail_apps::toLowerCopy(wmClassOrName), targetPx);
        if (!p.empty()) {
            auto bytes = detail_apps::readFileLimited(p);
            if (!bytes.empty()) return bytes;
        }
    }
    return {};
}

inline bool launchDesktopApp(const std::string& desktopId) {
    if (desktopId.empty()) return false;
    GDesktopAppInfo* info = detail_apps::openDesktopAppInfo(desktopId);
    if (!info) return false;
    GError* err = nullptr;
    gboolean ok = g_app_info_launch(G_APP_INFO(info), nullptr, nullptr, &err);
    if (err) {
        HostLogger::shared().warn(std::string("[apps] Failed to launch ") + desktopId + ": " + (err->message ? err->message : "unknown"));
        g_error_free(err);
    }
    g_object_unref(info);
    return ok != FALSE;
}

} // namespace d2x
