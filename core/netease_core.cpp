// netease_core.cpp —— 纯 Win32 实现：WinHTTP 发请求，BCrypt 做 AES-128-ECB / MD5
#include "netease_core.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "json.h"

#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

namespace ncm {

namespace {

const char* kUA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36";
const char* kEapiBase = "https://interface.music.163.com/eapi";
const char* kAesKey = "e82ckenh8dichen8";  // 16 字节，网易云 eapi 固定密钥
const char* kSeparator = "-36cd479b6b5-";

std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string to_hex(const unsigned char* data, size_t len, bool upper) {
    static const char* low = "0123456789abcdef";
    static const char* up = "0123456789ABCDEF";
    const char* table = upper ? up : low;
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(table[data[i] >> 4]);
        out.push_back(table[data[i] & 0x0F]);
    }
    return out;
}

std::string md5_hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) return std::string();
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char digest[16] = {0};
    std::string out;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                           static_cast<ULONG>(data.size()), 0) == 0 &&
            BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
            out = to_hex(digest, sizeof(digest), false);
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

// AES-128-ECB 加密（调用方自己补 PKCS7 填充）
std::string aes128_ecb_encrypt(const std::string& key, const std::string& plain) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE hkey = nullptr;
    std::string out;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return out;
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                          sizeof(BCRYPT_CHAIN_MODE_ECB), 0) == 0) {
        if (BCryptGenerateSymmetricKey(alg, &hkey, nullptr, 0,
                                       reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                                       static_cast<ULONG>(key.size()), 0) == 0) {
            ULONG need = 0;
            if (BCryptEncrypt(hkey, reinterpret_cast<PUCHAR>(const_cast<char*>(plain.data())),
                              static_cast<ULONG>(plain.size()), nullptr, nullptr, 0, nullptr, 0,
                              &need, 0) == 0 &&
                need > 0) {
                out.resize(need);
                ULONG done = 0;
                if (BCryptEncrypt(hkey, reinterpret_cast<PUCHAR>(const_cast<char*>(plain.data())),
                                  static_cast<ULONG>(plain.size()), nullptr, nullptr, 0,
                                  reinterpret_cast<PUCHAR>(&out[0]), need, &done, 0) == 0) {
                    out.resize(done);
                } else {
                    out.clear();
                }
            }
            BCryptDestroyKey(hkey);
        }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

// songId / playlistId 是直接拼进 JSON 数字位的，必须确认是纯数字，
// 否则（比如把整条歌单 URL 粘进来）会拼出非法 JSON，请求白白发出去
static bool all_digits(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
}

std::string id_of(const nj::Value& v, const char* key) {
    const nj::Value* x = v.find(key);
    if (!x) return std::string();
    if (x->type == nj::Type::String) return x->str;
    if (x->type == nj::Type::Number) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(std::llround(x->number)));
        return buf;
    }
    return std::string();
}

Song parse_song(const nj::Value& v) {
    Song s;
    s.id = id_of(v, "id");
    s.title = v.get_str("name");
    const nj::Value* artists = v.find("ar");
    if (!artists) artists = v.find("artists");
    if (artists && artists->is_array()) {
        for (const auto& a : artists->arr) {
            std::string name = a.get_str("name");
            if (name.empty()) continue;
            if (!s.artist.empty()) s.artist += " / ";
            s.artist += name;
        }
    }
    const nj::Value* album = v.find("al");
    if (!album) album = v.find("album");
    if (album) {
        s.album = album->get_str("name");
        s.cover = album->get_str("picUrl");
        if (s.cover.empty()) s.cover = album->get_str("pic_url");
    }

    int64_t dur = v.get_int("dt", 0);
    if (dur == 0) dur = v.get_int("duration", 0);
    s.duration_sec = static_cast<int>(dur > 10000 ? dur / 1000 : dur);
    s.fee = static_cast<int>(v.get_int("fee", 0));
    return s;
}

}  // namespace

std::string url_escape(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::string normalize_cookie(const std::string& raw) {
    std::string s = raw;
    // 去掉首尾空白和引号（用户常直接粘带引号的值）
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    if (!s.empty() && (s.front() == '"' || s.front() == '\'')) s.erase(s.begin());
    if (!s.empty() && (s.back() == '"' || s.back() == '\'')) s.pop_back();
    if (s.empty()) return s;
    if (s.find('=') == std::string::npos) {
        // 只填了 MUSIC_U 的值
        return "MUSIC_U=" + s + "; os=pc; appver=8.9.70";
    }
    return s;
}

std::string eapi_params(const std::string& path, const std::string& body_json) {
    std::string message = "nobody" + path + "use" + body_json + "md5forencrypt";
    std::string digest = md5_hex(message);
    if (digest.empty()) return std::string();
    std::string plain = path + kSeparator + body_json + kSeparator + digest;

    // PKCS7 填充
    size_t pad = 16 - (plain.size() % 16);
    plain.append(pad, static_cast<char>(pad));

    std::string cipher = aes128_ecb_encrypt(kAesKey, plain);
    if (cipher.empty()) return std::string();
    return to_hex(reinterpret_cast<const unsigned char*>(cipher.data()), cipher.size(), true);
}

std::string http_post(const std::string& url, const std::string& form_body,
                      const std::string& cookie, std::string* err) {
    std::string result;
    auto set_err = [&](const char* msg) {
        if (err && err->empty()) *err = msg;
    };

    std::wstring wurl = widen(url);
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[2048] = {0};
    wchar_t extra[1024] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 1023;
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        set_err("URL 解析失败");
        return result;
    }

    HINTERNET session = WinHttpOpen(L"foo_netease/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        set_err("WinHttpOpen 失败");
        return result;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 20000, 30000);

    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        set_err("连接失败");
        return result;
    }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    std::wstring target = std::wstring(path) + extra;
    HINTERNET request = WinHttpOpenRequest(connect, L"POST", target.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        set_err("创建请求失败");
        return result;
    }

    std::string headers = "User-Agent: ";
    headers += kUA;
    headers += "\r\nReferer: https://music.163.com\r\nOrigin: https://music.163.com\r\n";
    headers += "Content-Type: application/x-www-form-urlencoded\r\n";
    if (!cookie.empty()) headers += "Cookie: " + cookie + "\r\n";
    std::wstring wheaders = widen(headers);

    BOOL sent = WinHttpSendRequest(request, wheaders.c_str(), static_cast<DWORD>(-1),
                                   const_cast<char*>(form_body.data()),
                                   static_cast<DWORD>(form_body.size()),
                                   static_cast<DWORD>(form_body.size()), 0);
    if (!sent) {
        set_err("发送失败（网络不通或超时）");
    } else if (!WinHttpReceiveResponse(request, nullptr)) {
        set_err("接收响应失败");
    } else {
        char buf[16384];
        for (;;) {
            DWORD read = 0;
            if (!WinHttpReadData(request, buf, sizeof(buf), &read)) break;
            if (read == 0) break;
            result.append(buf, read);
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return result;
}

bool http_get(const std::string& url, std::string& out, std::string* err) {
    out.clear();
    auto set_err = [&](const char* msg) {
        if (err && err->empty()) *err = msg;
    };

    std::wstring wurl = widen(url);
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[2048] = {0};
    wchar_t extra[1024] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2047;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 1023;
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        set_err("URL 解析失败");
        return false;
    }

    HINTERNET session = WinHttpOpen(L"foo_netease/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        set_err("WinHttpOpen 失败");
        return false;
    }
    WinHttpSetTimeouts(session, 15000, 15000, 20000, 30000);

    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        set_err("连接失败");
        return false;
    }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    std::wstring target = std::wstring(path) + extra;
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", target.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        set_err("创建请求失败");
        return false;
    }

    std::string headers = "User-Agent: ";
    headers += kUA;
    headers += "\r\nReferer: https://music.163.com/\r\n";
    std::wstring wheaders = widen(headers);

    bool ok = false;
    // 网易云图床有时会 302 到另一个 CDN 域名，默认策略是「不跟随」，这里放开
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

    if (!WinHttpSendRequest(request, wheaders.c_str(), static_cast<DWORD>(-1),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        set_err("发送失败（网络不通或超时）");
    } else if (!WinHttpReceiveResponse(request, nullptr)) {
        set_err("接收响应失败");
    } else {
        DWORD status = 0;
        DWORD status_len = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_len,
                            WINHTTP_NO_HEADER_INDEX);
        if (status != 0 && status != 200) {
            set_err("HTTP 状态异常");
        } else {
            char buf[16384];
            for (;;) {
                DWORD read = 0;
                if (!WinHttpReadData(request, buf, sizeof(buf), &read)) break;
                if (read == 0) break;
                out.append(buf, read);
            }
            ok = !out.empty();
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    if (!ok) out.clear();
    return ok;
}

std::string eapi_call(const std::string& path, const std::string& body_json,
                      const std::string& cookie, std::string* err, const char* query) {
    std::string params = eapi_params(path, body_json);
    if (params.empty()) {
        if (err && err->empty()) *err = "eapi 签名失败";
        return std::string();
    }
    std::string form = "params=" + params;
    // query 只拼在 URL 上，不参与签名（签名用的是纯路由 path）
    std::string url = std::string(kEapiBase) + path;
    if (query && *query) {
        url += '?';
        url += query;
    }
    return http_post(url, form, cookie, err);
}

bool fetch_daily(const std::string& cookie, int limit, std::vector<Song>& out, std::string* err) {
    std::string body = "{\"limit\":" + std::to_string(limit > 0 ? limit : 30) +
                       ",\"offset\":0,\"total\":true,\"csrf_token\":\"\"}";
    std::string resp = eapi_call("/api/v3/discovery/recommend/songs", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "响应为空（cookie 无效或网络异常）";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "JSON 解析失败：" + perr;
        return false;
    }
    int64_t code = root.get_int("code", -1);
    if (code != 200) {
        if (err) *err = "接口返回 code=" + std::to_string(code);
        return false;
    }
    const nj::Value* data = root.find("data");
    const nj::Value* songs = data ? data->find("dailySongs") : nullptr;
    if (!songs || !songs->is_array() || songs->arr.empty()) {
        if (err) *err = "dailySongs 为空（多半是没填 cookie）";
        return false;
    }
    out.clear();
    for (const auto& item : songs->arr) {
        Song s = parse_song(item);
        if (!s.id.empty() && !s.title.empty()) out.push_back(s);
        if (limit > 0 && static_cast<int>(out.size()) >= limit) break;
    }
    return !out.empty();
}

bool fetch_intelligence(const std::string& cookie, const std::string& seed_song_id,
                        const std::string& playlist_id, std::vector<Song>& out,
                        std::string* err, bool* unsupported) {
    if (unsupported) *unsupported = false;
    if (seed_song_id.empty() || playlist_id.empty()) {
        if (err) *err = "心动模式缺少种子歌曲 ID 或歌单 ID";
        return false;
    }
    if (!all_digits(seed_song_id) || !all_digits(playlist_id)) {
        if (err) *err = "种子 ID / 歌单 ID 必须是纯数字。\n\n"
                        "歌单 ID 是地址栏 playlist?id= 后面那串数字，别把整条网址粘进来。";
        return false;
    }
    std::string body = "{\"songId\":" + seed_song_id + ",\"playlistId\":" + playlist_id +
                       ",\"startMusicId\":" + seed_song_id +
                       ",\"count\":200,\"type\":\"fromPlaylist\",\"csrf_token\":\"\"}";
    std::string resp = eapi_call("/api/playmode/intelligence/list", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "响应为空（cookie 无效或网络异常）";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "JSON 解析失败：" + perr;
        return false;
    }
    // 先看业务码：这个接口的「不支持该歌单类型」是 code=400，
    // data 是 null，光看 data 分不清是「没歌」还是「歌单不认」
    int64_t code = root.get_int("code", -1);
    if (code != 200) {
        std::string msg = root.get_str("message");
        if (unsupported && code == 400 && msg.find("歌单类型") != std::string::npos) *unsupported = true;
        if (err) *err = "code=" + std::to_string(code) + (msg.empty() ? std::string() : " " + msg);
        return false;
    }
    const nj::Value* data = root.find("data");
    if (!data || !data->is_array() || data->arr.empty()) {
        if (err) *err = "心动模式没有返回歌曲（歌单 ID 是否真实存在？种子 ID 是否正确？）";
        return false;
    }
    out.clear();
    for (const auto& item : data->arr) {
        const nj::Value* info = item.find("songInfo");
        if (!info) continue;
        Song s = parse_song(*info);
        if (!s.id.empty() && !s.title.empty()) out.push_back(s);
    }
    return !out.empty();
}

bool fetch_playlist(const std::string& cookie, const std::string& playlist_id,
                    std::vector<Song>& out, std::string* err) {
    out.clear();
    if (!all_digits(playlist_id)) {
        if (err) *err = "歌单 ID 必须是纯数字（地址栏 playlist?id= 后面那串）";
        return false;
    }
    std::string body = "{\"id\":" + playlist_id + ",\"n\":1000,\"s\":8,\"csrf_token\":\"\"}";
    std::string resp = eapi_call("/api/v6/playlist/detail", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "取歌单响应为空";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "歌单 JSON 解析失败：" + perr;
        return false;
    }
    int64_t code = root.get_int("code", -1);
    if (code != 200) {
        if (err) *err = "歌单接口 code=" + std::to_string(code);
        return false;
    }
    const nj::Value* pl = root.find("playlist");
    const nj::Value* tracks = pl ? pl->find("tracks") : nullptr;
    if (!tracks || !tracks->is_array() || tracks->arr.empty()) {
        if (err) *err = "歌单是空的（ID 是否正确？是不是别人的私密歌单？）";
        return false;
    }
    for (const auto& item : tracks->arr) {
        Song s = parse_song(item);
        if (!s.id.empty() && !s.title.empty()) out.push_back(s);
    }
    return !out.empty();
}

bool fetch_simi(const std::string& cookie, const std::string& song_id, int limit,
                std::vector<Song>& out, std::string* err) {
    out.clear();
    if (!all_digits(song_id)) {
        if (err) *err = "种子歌曲 ID 必须是纯数字";
        return false;
    }
    // 实测这个接口一次就给 5 首，limit 再大也没用，offset 也不翻页
    std::string body = "{\"songid\":" + song_id + ",\"limit\":" +
                       std::to_string(limit > 0 ? limit : 5) + ",\"offset\":0,\"csrf_token\":\"\"}";
    std::string resp = eapi_call("/api/v1/discovery/simiSong", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "相似歌曲响应为空";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "相似歌曲 JSON 解析失败：" + perr;
        return false;
    }
    const nj::Value* songs = root.find("songs");
    if (!songs || !songs->is_array() || songs->arr.empty()) {
        if (err) *err = "没有相似歌曲";
        return false;
    }
    for (const auto& item : songs->arr) {
        Song s = parse_song(item);
        if (!s.id.empty() && !s.title.empty()) out.push_back(s);
    }
    return !out.empty();
}

bool search_song_id(const std::string& cookie, const std::string& title,
                    const std::string& artist, std::string& out_id, std::string* err) {
    out_id.clear();
    std::string keyword = title;
    if (!artist.empty()) keyword += " " + artist;
    if (keyword.empty()) {
        if (err) *err = "当前播放的歌曲没有标题信息";
        return false;
    }
    std::string body = "{\"s\":\"" + json_escape(keyword) +
                       "\",\"type\":1,\"limit\":1,\"offset\":0,\"total\":true}";
    std::string resp = eapi_call("/api/cloudsearch/pc", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "搜索响应为空";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "搜索 JSON 解析失败：" + perr;
        return false;
    }
    const nj::Value* result = root.find("result");
    const nj::Value* songs = result ? result->find("songs") : nullptr;
    if (!songs || !songs->is_array() || songs->arr.empty()) {
        if (err) *err = "搜不到这首歌：" + keyword;
        return false;
    }
    out_id = id_of(songs->arr[0], "id");
    return !out_id.empty();
}

bool fetch_urls(const std::string& cookie, const std::vector<std::string>& ids,
                const std::string& level, std::map<std::string, SongUrl>& out, std::string* err) {
    out.clear();
    if (ids.empty()) return true;
    std::string ids_json = "[";
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i) ids_json += ",";
        ids_json += ids[i];
    }
    ids_json += "]";
    std::string body = "{\"ids\":\"" + json_escape(ids_json) + "\",\"level\":\"" + level +
                       "\",\"encodeType\":\"flac\",\"csrf_token\":\"\"}";
    std::string resp = eapi_call("/api/song/enhance/player/url/v1", body, cookie, err);
    if (resp.empty()) {
        if (err && err->empty()) *err = "取直链响应为空";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "取直链 JSON 解析失败：" + perr;
        return false;
    }
    const nj::Value* data = root.find("data");
    if (!data || !data->is_array()) {
        if (err) *err = "取直链返回结构异常";
        return false;
    }
    for (const auto& item : data->arr) {
        std::string id = id_of(item, "id");
        std::string url = item.get_str("url");
        if (id.empty() || url.empty()) continue;
        SongUrl su;
        su.url = url;
        su.bitrate = static_cast<int>(item.get_int("br", 0));
        su.type = item.get_str("type");
        if (su.type.empty()) su.type = item.get_str("encodeType");
        if (su.type.empty()) {
            // 接口没给就按扩展名猜（去掉 ?query 后再找最后一个点）
            std::string bare = url.substr(0, url.find_first_of("?#"));
            size_t dot = bare.find_last_of('.');
            if (dot != std::string::npos && bare.size() - dot <= 6) su.type = bare.substr(dot + 1);
        }
        out[id] = su;
    }
    return true;
}

bool fetch_urls(const std::string& cookie, const std::vector<std::string>& ids,
                const std::string& level, std::map<std::string, std::string>& out, std::string* err) {
    std::map<std::string, SongUrl> tmp;
    if (!fetch_urls(cookie, ids, level, tmp, err)) return false;
    out.clear();
    for (const auto& kv : tmp) out[kv.first] = kv.second.url;
    return true;
}

bool fetch_lyric(const std::string& cookie, const std::string& song_id,
                 std::string& out_lrc, std::string* err) {
    out_lrc.clear();
    if (song_id.empty()) {
        if (err) *err = "歌曲 id 为空";
        return false;
    }
    // id 一般是纯数字，按数字塞进 JSON；万一不是就退回字符串，别拼出非法 JSON
    bool numeric = song_id.find_first_not_of("0123456789") == std::string::npos;
    std::string id_json = numeric ? song_id : ("\"" + json_escape(song_id) + "\"");

    std::string body = "{\"id\":" + id_json + ",\"lv\":-1,\"kv\":-1,\"tv\":-1,\"csrf_token\":\"\"}";
    // 歌词接口的 lv/kv/tv 习惯走 query，body 里也带一份，两边都照顾到
    std::string resp = eapi_call("/api/song/lyric", body, cookie, err, "lv=-1&kv=-1&tv=-1");
    if (resp.empty()) {
        if (err && err->empty()) *err = "歌词响应为空";
        return false;
    }
    nj::Value root;
    std::string perr;
    if (!nj::parse(resp, root, &perr)) {
        if (err) *err = "歌词 JSON 解析失败：" + perr;
        return false;
    }
    const nj::Value* lrc = root.find("lrc");
    if (lrc) out_lrc = lrc->get_str("lyric");

    // 纯音乐会返回 "nolyric"，无版权 / 未登录时给空串
    if (out_lrc.empty() || out_lrc.find_first_not_of(" \r\n\t") == std::string::npos) {
        out_lrc.clear();
        if (err && err->empty()) *err = "这首歌没有歌词（纯音乐或无版权）";
        return false;
    }
    return true;
}

std::string build_m3u8(const std::vector<Song>& songs,
                       const std::map<std::string, std::string>& urls) {
    std::string out = "#EXTM3U\r\n";
    for (const auto& s : songs) {
        auto it = urls.find(s.id);
        if (it == urls.end() || it->second.empty()) continue;
        std::string label = s.artist.empty() ? s.title : (s.artist + " - " + s.title);
        out += "#EXTINF:" + std::to_string(s.duration_sec) + "," + label + "\r\n";
        out += it->second + "\r\n";
    }
    return out;
}

std::string level_name(int index) {
    switch (index) {
        case 0: return "standard";
        case 1: return "higher";
        case 3: return "lossless";
        default: return "exhigh";
    }
}

}  // namespace ncm
