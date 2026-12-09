// netease_core.h —— 网易云接口核心（纯 Win32：WinHTTP + BCrypt）
//
// 刻意不依赖 foobar2000 SDK，这样这部分代码可以单独用 MinGW/MSVC 编译和跑测试，
// 组件里只是薄薄一层胶水（菜单、设置页、写播放列表）。
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ncm {

struct Song {
    std::string id;           // 歌曲 id（十进制字符串，接口里可能是数字也可能是字符串）
    std::string title;
    std::string artist;
    std::string album;
    std::string cover;        // 封面图地址（网易云 CDN，可能为空）
    int duration_sec = 0;     // 秒
    int fee = 0;              // 0 免费 / 1 VIP / 4 付费专辑 / 8 低音质免费
};

// 一条直链的附加信息，用来填 fb2k 的「详细信息」
struct SongUrl {
    std::string url;
    int bitrate = 0;          // bps，0 表示未知
    std::string type;         // mp3 / flac ...（取自接口或扩展名）
};

// ---- 底层 ----

// 把 cookie 设置整理成请求头要用的形式：只填了 MUSIC_U 值也能用
std::string normalize_cookie(const std::string& raw);

// application/x-www-form-urlencoded 的百分号转义（UTF-8 逐字节）
std::string url_escape(const std::string& s);

// eapi 签名：AES-128-ECB(PKCS7) 后转大写十六进制
std::string eapi_params(const std::string& path, const std::string& body_json);

// 底层 POST，body 已经是 urlencoded 形式；失败返回空串并写 err
std::string http_post(const std::string& url, const std::string& form_body,
                      const std::string& cookie, std::string* err);

// eapi 调用，返回响应 JSON 原文。query 只拼在 URL 上，不参与签名。
std::string eapi_call(const std::string& path, const std::string& body_json,
                      const std::string& cookie, std::string* err, const char* query = nullptr);

// ---- 业务 ----

// 每日推荐：/api/v3/discovery/recommend/songs
bool fetch_daily(const std::string& cookie, int limit, std::vector<Song>& out, std::string* err);

// 心动模式：/api/playmode/intelligence/list（需要种子 songId + 一个歌单 id）
//
// 实测（2026-12）：这个接口只认「我喜欢的音乐」（playlist.specialType == 5）。
// 普通歌单 / 官方榜单都会返回 code=400 + "不支持该歌单类型"。
// 遇到这种情况把 unsupported 置 true 并返回 false，让上层走替代方案，
// 而不是弹一个用户没法处理的错误。
bool fetch_intelligence(const std::string& cookie, const std::string& seed_song_id,
                        const std::string& playlist_id, std::vector<Song>& out,
                        std::string* err, bool* unsupported = nullptr);

// 歌单内容：/api/v6/playlist/detail（n=1000，够覆盖几千首的歌单）
bool fetch_playlist(const std::string& cookie, const std::string& playlist_id,
                    std::vector<Song>& out, std::string* err);

// 相似歌曲：/api/v1/discovery/simiSong。一次最多给 5 首（limit/offset 都不生效），
// 返回的是旧版字段（artists / album / duration），parse_song 已经兼容。
bool fetch_simi(const std::string& cookie, const std::string& song_id, int limit,
                std::vector<Song>& out, std::string* err);

// 按「歌名 + 歌手」搜一个 songId（用于「以当前播放歌曲为种子」）
bool search_song_id(const std::string& cookie, const std::string& title,
                    const std::string& artist, std::string& out_id, std::string* err);

// 取播放直链；返回 id -> url（拿不到的不会出现在结果里）
bool fetch_urls(const std::string& cookie, const std::vector<std::string>& ids,
                const std::string& level, std::map<std::string, std::string>& out, std::string* err);

// 同上，但顺带带回码率和格式，用于填元信息
bool fetch_urls(const std::string& cookie, const std::vector<std::string>& ids,
                const std::string& level, std::map<std::string, SongUrl>& out, std::string* err);

// 二进制安全的 GET（取封面图用）。失败返回 false 并写 err
bool http_get(const std::string& url, std::string& out, std::string* err);

// 取歌词。out_lrc 是 LRC 文本（带 [mm:ss.xx] 时间轴，多行）。
// 纯音乐 / 无版权 / 未登录都可能拿不到，返回 false 并写 err。
bool fetch_lyric(const std::string& cookie, const std::string& song_id,
                 std::string& out_lrc, std::string* err);

// 生成 m3u8 内容（只有拿到直链的才会写进去）
std::string build_m3u8(const std::vector<Song>& songs,
                       const std::map<std::string, std::string>& urls);

// 音质档位名 → 接口的 level 参数
std::string level_name(int index);  // 0 standard / 1 higher / 2 exhigh / 3 lossless

}  // namespace ncm
