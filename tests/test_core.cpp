// test_core.cpp —— 在 Windows 上用 MinGW/MSVC 单独跑核心逻辑，不需要 foobar2000
//
// 编译：
//   g++ -std=c++17 -O2 core/netease_core.cpp tests/test_core.cpp -lwinhttp -lbcrypt -o test_core.exe
// 运行：
//   set NETEASE_COOKIE=MUSIC_U=xxxx   （或直接把 cookie 写进同目录 cookie.txt）
//   test_core.exe
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../core/netease_core.h"

static std::string load_cookie() {
    const char* env = std::getenv("NETEASE_COOKIE");
    if (env && *env) return ncm::normalize_cookie(env);
    std::ifstream f("cookie.txt");
    if (f) {
        std::stringstream ss;
        ss << f.rdbuf();
        return ncm::normalize_cookie(ss.str());
    }
    return std::string();
}

int main() {
    std::string cookie = load_cookie();
    std::cout << "cookie: " << (cookie.empty() ? "(空，只能测签名)" : "已加载") << "\n\n";

    // 1) 签名自检：同一个 body 在 Python 里算出来是固定值，两边必须一致
    std::string body = "{\"limit\":3,\"offset\":0,\"total\":true,\"csrf_token\":\"\"}";
    std::string params = ncm::eapi_params("/api/v3/discovery/recommend/songs", body);
    std::cout << "[1] eapi_params 前 64 字符: " << params.substr(0, 64) << "...\n";
    std::cout << "    长度 " << params.size() << "（应为 16 的倍数）\n\n";

    if (cookie.empty()) {
        std::cout << "没有 cookie，跳过接口测试。\n";
        return 0;
    }

    std::string err;

    // 2) 每日推荐
    std::vector<ncm::Song> daily;
    err.clear();
    if (ncm::fetch_daily(cookie, 5, daily, &err)) {
        std::cout << "[2] 每日推荐 " << daily.size() << " 首：\n";
        for (size_t i = 0; i < daily.size() && i < 5; ++i) {
            const auto& s = daily[i];
            std::cout << "    " << s.id << "  " << s.title << " - " << s.artist << "  [" << s.album
                      << "]  " << s.duration_sec << "s  fee=" << s.fee << "\n";
        }
    } else {
        std::cout << "[2] 每日推荐失败：" << err << "\n";
    }
    std::cout << "\n";

    // 3) 按歌名搜 songId
    std::string seed;
    err.clear();
    if (ncm::search_song_id(cookie, "Solitude", "坂本龍一", seed, &err)) {
        std::cout << "[3] 搜到 songId = " << seed << "\n";
    } else {
        std::cout << "[3] 搜索失败：" << err << "\n";
    }
    std::cout << "\n";

    // 4) 心动模式（需要一个真实歌单 id，命令行第一个参数传）
    const char* pl = std::getenv("NETEASE_PLAYLIST");
    std::string playlist_id = pl ? pl : "";
    if (!playlist_id.empty() && !seed.empty()) {
        std::vector<ncm::Song> fm;
        err.clear();
        if (ncm::fetch_intelligence(cookie, seed, playlist_id, fm, &err)) {
            std::cout << "[4] 心动模式 " << fm.size() << " 首，前 5：\n";
            for (size_t i = 0; i < fm.size() && i < 5; ++i) {
                std::cout << "    " << fm[i].id << "  " << fm[i].title << " - " << fm[i].artist
                          << "\n";
            }
        } else {
            std::cout << "[4] 心动模式失败：" << err << "\n";
        }
    } else {
        std::cout << "[4] 跳过（需要 NETEASE_PLAYLIST 和种子 ID）\n";
    }
    std::cout << "\n";

    // 5) 取直链 + 生成 m3u8
    if (!daily.empty()) {
        std::vector<std::string> ids;
        for (size_t i = 0; i < daily.size() && i < 3; ++i) ids.push_back(daily[i].id);
        std::map<std::string, std::string> urls;
        err.clear();
        if (ncm::fetch_urls(cookie, ids, "exhigh", urls, &err)) {
            std::cout << "[5] 直链拿到 " << urls.size() << "/" << ids.size() << " 条\n";
            std::string m3u = ncm::build_m3u8(daily, urls);
            std::ofstream out("test_out.m3u8", std::ios::binary);
            out << m3u;
            out.close();
            std::cout << "    已写出 test_out.m3u8（" << m3u.size() << " 字节）\n";
        } else {
            std::cout << "[5] 取直链失败：" << err << "\n";
        }
    }
    return 0;
}
