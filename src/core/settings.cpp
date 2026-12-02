#include "core/settings.h"
#include "core/str.h"
#include "core/json.h"
#include "core/log.h"

#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace bd {

std::wstring appDataDir() {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p)) && p) {
        out = p;
        out += L"\\bilidown-native";
        CoTaskMemFree(p);
    } else {
        out = L".\\bilidown-native";
    }
    CreateDirectoryW(out.c_str(), nullptr);
    return out;
}

Settings& Settings::get() {
    static Settings s;
    return s;
}

std::wstring Settings::defaultDownDirectory() {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p)) && p) {
        out = p;
        CoTaskMemFree(p);
    } else {
        out = L".";
    }
    return out;
}

bool Settings::load(const std::wstring& profileDir) {
    path_ = profileDir + L"\\settings.json";

    // 默认值
    downDirectory = defaultDownDirectory();

    FILE* f = _wfopen(path_.c_str(), L"rb");
    if (!f) { logf("settings: no file at %s, using defaults", ws2u8(path_).c_str()); return false; }

    std::string raw;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) raw.append(buf, n);
    fclose(f);

    // 别人（编辑器、PowerShell）写回的文件常带 UTF-8 BOM，JSON 解析器不认，整份配置会被丢弃。
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        raw.erase(0, 3);
    }

    std::string err;
    auto j = JsonValue::parse(raw, &err);
    if (!j || j->type() != JsonValue::Type::Object) {
        logf("settings: parse failed (%s), using defaults", err.c_str());
        return false;
    }

    auto ws = [](const JsonPtr& p) -> std::wstring {
        return p && p->type() == JsonValue::Type::String ? u82ws(p->asString()) : std::wstring();
    };
    auto num = [](const JsonPtr& p, int64_t def) -> int64_t {
        return p && p->type() == JsonValue::Type::Number ? p->asInt() : def;
    };
    auto b = [](const JsonPtr& p, bool def) -> bool {
        return p && p->type() == JsonValue::Type::Bool ? p->asBool() : def;
    };

    if (!ws(j->get("downDirectory")).empty()) downDirectory = ws(j->get("downDirectory"));
    maxDownCount   = (int)num(j->get("maxDownCount"), 1);
    connections    = (int)num(j->get("connections"), 16);
    videoQn        = (int)num(j->get("videoQn"), 16);
    audioQn        = (int)num(j->get("audioQn"), 64);
    if (!ws(j->get("videoEncoding")).empty()) videoEncoding = ws(j->get("videoEncoding"));
    darkTheme      = b(j->get("darkTheme"), false);
    theme          = ws(j->get("theme"));
    if (theme.empty()) theme = darkTheme ? L"dark" : L"light";
    windowW        = (int)num(j->get("windowW"), 1180);
    windowH        = (int)num(j->get("windowH"), 760);
    windowX        = (int)num(j->get("windowX"), -1);
    windowY        = (int)num(j->get("windowY"), -1);
    cookie         = ws(j->get("cookie"));
    buid           = ws(j->get("buid"));
    telemetry      = b(j->get("telemetry"), false);
    eulaAccepted   = b(j->get("eulaAccepted"), false);
    eulaVersion    = (int)num(j->get("eulaVersion"), 0);

    if (maxDownCount < 1) maxDownCount = 1;
    if (maxDownCount > 8) maxDownCount = 8;
    if (connections < 1) connections = 1;
    if (connections > 32) connections = 32;
    logf("settings: loaded from %s", ws2u8(path_).c_str());
    return true;
}

bool Settings::save() const {
    auto j = JsonValue::makeObject();
    j->set("downDirectory", ws2u8(downDirectory));
    j->set("maxDownCount", (int64_t)maxDownCount);
    j->set("connections", (int64_t)connections);
    j->set("videoQn", (int64_t)videoQn);
    j->set("audioQn", (int64_t)audioQn);
    j->set("videoEncoding", ws2u8(videoEncoding));
    j->set("darkTheme", darkTheme);
    j->set("theme", ws2u8(theme));
    j->set("windowW", (int64_t)windowW);
    j->set("windowH", (int64_t)windowH);
    j->set("windowX", (int64_t)windowX);
    j->set("windowY", (int64_t)windowY);
    j->set("cookie", ws2u8(cookie));
    j->set("buid", ws2u8(buid));
    j->set("telemetry", telemetry);
    j->set("eulaAccepted", eulaAccepted);
    j->set("eulaVersion", (int64_t)eulaVersion);

    std::string text = j->dump(2);
    FILE* f = _wfopen(path_.c_str(), L"wb");
    if (!f) { logf("settings: cannot write %s", ws2u8(path_).c_str()); return false; }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return true;
}

} // namespace bd