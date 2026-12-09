// foo_netease.cpp —— foobar2000 组件：把「网易云每日推荐 / 心动模式」加进播放列表
//
// 菜单：文件 → 添加 → 网易云音乐 → {添加每日推荐, 添加心动模式}
// 设置：设置 → 工具 → 网易云音乐
//
// 网络与签名逻辑在 ../core/netease_core.cpp（纯 Win32，可独立编译测试），
// 这里只负责：读配置、开进度框、跑任务、把 m3u8 变成播放列表条目。
#include <SDK/foobar2000.h>   // 纯 SDK 总头（不含 ATL/WTL），必须先于其他 SDK 头
#include <SDK/cfg_var.h>
#include <SDK/threaded_process.h>
#include <SDK/playlist_loader.h>
#include <SDK/playlist.h>
#include <SDK/menu.h>
#include <SDK/preferences_page.h>
#include <SDK/popup_message.h>
#include <SDK/console.h>
#include <SDK/core_api.h>
#include <SDK/metadb.h>
#include <SDK/metadb_handle.h>
#include <SDK/playback_control.h>
#include <SDK/titleformat.h>
#include <SDK/file_info.h>
#include <SDK/filesystem.h>
#include <SDK/service_impl.h>
#include <SDK/abort_callback_impl.h>
#include <SDK/coreDarkMode.h>   // 暗色模式钩子（SDK 自带，不需要 helpers/libPPUI）
#include <SDK/file_info_impl.h> // file_info_impl，用来造元信息
#include <SDK/album_art.h>      // album_art_extractor / album_art_ids
#include <SDK/album_art_helpers.h>

#include <cstdio>   // swprintf_s
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../core/netease_core.h"
#include "resource.h"

using namespace cfg_var_modern;

DECLARE_COMPONENT_VERSION("网易云音乐 每日推荐/心动模式", "1.1",
                          "把网易云每日推荐与心动模式直接拉进 foobar2000 播放列表\n"
                          "作者：你自己\n"
                          "注意：需要自己填 MUSIC_U，且播放直链有时效（几小时）。");

VALIDATE_COMPONENT_FILENAME("foo_netease.dll");

// ---------------------------------------------------------------- 配置项
static constexpr GUID guid_cfg_cookie = {0x7b1e4c02, 0x5d3a, 0x4f18, {0x9a, 0x21, 0x6b, 0x8c, 0x44, 0x0e, 0xd7, 0x51}};
static constexpr GUID guid_cfg_playlist = {0x2c8f9a13, 0x6e44, 0x4b90, {0x83, 0x5f, 0x17, 0xc2, 0x9d, 0x60, 0xab, 0x3e}};
static constexpr GUID guid_cfg_seed_mode = {0x94d0c7a5, 0x1b62, 0x4a77, {0xb2, 0x0c, 0x5e, 0x38, 0x71, 0x9f, 0x26, 0xc4}};
static constexpr GUID guid_cfg_seed_song = {0x51a3b8d6, 0x7f29, 0x4c05, {0xa6, 0x74, 0x2b, 0xd8, 0x39, 0x15, 0xe0, 0x88}};
static constexpr GUID guid_cfg_count = {0x3e7d0f84, 0x9c15, 0x4a2b, {0x95, 0x3a, 0x6d, 0x04, 0xbe, 0x72, 0x1f, 0x63}};
static constexpr GUID guid_cfg_level = {0xc60b2e57, 0x4a83, 0x4d19, {0x8f, 0x2d, 0x51, 0xa7, 0x33, 0xc8, 0x96, 0x0b}};
static constexpr GUID guid_cfg_newlist = {0x18f5a3c9, 0x2d70, 0x4e64, {0xb7, 0x91, 0x0a, 0x4c, 0x62, 0xd5, 0x38, 0xfe}};
static constexpr GUID guid_cfg_cover = {0x6a1d47e2, 0x0b93, 0x4c58, {0x9e, 0x72, 0x3a, 0xd6, 0x15, 0x8f, 0xc0, 0x47}};

static cfg_string cfg_cookie(guid_cfg_cookie, "");
static cfg_string cfg_playlist(guid_cfg_playlist, "");
static cfg_int cfg_seed_mode(guid_cfg_seed_mode, 0);   // 0 当前播放 1 手填 2 每日推荐首曲
static cfg_string cfg_seed_song(guid_cfg_seed_song, "");
static cfg_int cfg_count(guid_cfg_count, 30);
static cfg_int cfg_level(guid_cfg_level, 2);           // 0 standard 1 higher 2 exhigh 3 lossless
static cfg_int cfg_newlist(guid_cfg_newlist, 0);       // 0 追加到当前列表 1 新建列表

// ---------------------------------------------------------------- 小工具
static std::string utf16_to_utf8(const wchar_t* w, int len) {
    if (!w || len <= 0) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::string();
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, &out[0], need, nullptr, nullptr);
    return out;
}

static std::wstring utf8_to_utf16(const char* s) {
    if (!s || !*s) return std::wstring();
    int len = static_cast<int>(strlen(s));
    int need = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
    if (need <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, len, &out[0], need);
    return out;
}

// ---------------------------------------------------------------- 元信息 / 封面
// 两张「表」：
//   g_cover_of    —— 直链 -> 封面图地址，建条目时登记，供 album_art_extractor 认领
//   g_cover_cache —— 封面图地址 -> 图片字节，避免同一张图反复下载
// g_cover_of 会存进配置，重启后封面照样能显示；g_cover_cache 只在内存里。
static std::mutex g_cover_lock;
static std::map<std::string, std::string> g_cover_of;
static std::map<std::string, std::string> g_cover_cache;
static std::once_flag g_cover_db_once;

static cfg_string cfg_cover_db(guid_cfg_cover, "");

// 从配置里恢复「直链 -> 封面」。cfg_var 不能在静态初始化阶段读，所以延迟到第一次用到时。
static void ensure_cover_db_loaded() {
    std::call_once(g_cover_db_once, [] {
        std::string raw = cfg_cover_db.get().c_str();
        std::lock_guard<std::mutex> guard(g_cover_lock);
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t nl = raw.find('\n', pos);
            std::string line = raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = (nl == std::string::npos) ? raw.size() : nl + 1;
            size_t tab = line.find('\t');
            if (tab == std::string::npos || tab == 0) continue;
            g_cover_of[line.substr(0, tab)] = line.substr(tab + 1);
        }
    });
}

static void save_cover_db() {
    std::string s;
    {
        std::lock_guard<std::mutex> guard(g_cover_lock);
        if (g_cover_of.size() > 800) g_cover_of.clear();   // 简单限个上限，别无限膨胀
        s.reserve(g_cover_of.size() * 96);
        for (const auto& kv : g_cover_of) {
            s += kv.first;
            s += '\t';
            s += kv.second;
            s += '\n';
        }
    }
    cfg_cover_db = s.c_str();
}

static void register_cover(const std::string& track_url, const std::string& cover_url) {
    if (track_url.empty() || cover_url.empty()) return;
    ensure_cover_db_loaded();
    std::lock_guard<std::mutex> guard(g_cover_lock);
    g_cover_of[track_url] = cover_url;
}

// 网易云图床支持 ?param=WxH 缩放，没必要拉原图
static std::string cover_thumb_url(const std::string& url) {
    if (url.find("music.126.net") == std::string::npos) return url;
    return url + (url.find('?') == std::string::npos ? "?param=300y300" : "&param=300y300");
}

// 给「我们自己加进去的直链」提供封面
class netease_art_extractor : public album_art_extractor {
public:
    bool is_our_path(const char* path, const char*) override {
        if (!path) return false;
        ensure_cover_db_loaded();
        std::lock_guard<std::mutex> guard(g_cover_lock);
        return g_cover_of.find(path) != g_cover_of.end();
    }

    album_art_extractor_instance_ptr open(file_ptr, const char* path, abort_callback& abort) override {
        service_ptr_t<album_art_extractor_instance_simple> inst =
            new service_impl_t<album_art_extractor_instance_simple>();

        ensure_cover_db_loaded();
        std::string cover;
        {
            std::lock_guard<std::mutex> guard(g_cover_lock);
            auto it = g_cover_of.find(path ? path : "");
            // 不认识就返回空实例（等于「没有封面」），不会打断别的提取器
            if (it == g_cover_of.end()) return inst;
            cover = it->second;
        }

        std::string bytes;
        {
            std::lock_guard<std::mutex> guard(g_cover_lock);
            auto it = g_cover_cache.find(cover);
            if (it != g_cover_cache.end()) bytes = it->second;
        }
        if (bytes.empty()) {
            std::string err;
            if (!ncm::http_get(cover_thumb_url(cover), bytes, &err) || bytes.empty()) {
                console::printf("foo_netease: 取封面失败（%s）", err.c_str());
                return inst;
            }
            std::lock_guard<std::mutex> guard(g_cover_lock);
            g_cover_cache[cover] = bytes;
        }

        abort.check();
        inst->set(album_art_ids::cover_front, album_art_data_impl::g_create(bytes.data(), bytes.size()));
        return inst;
    }
};

static service_factory_single_t<netease_art_extractor> g_art_factory;

// 把网易云接口给的元信息灌进 metadb。不落盘、不改文件，只在内存里挂一份「提示」，
// 播放列表和属性页立刻就能看到，真正播放时 fb2k 会用流里的真实信息覆盖它。
static void apply_metadata(const metadb_handle_list& handles,
                           const std::vector<const ncm::Song*>& songs,
                           const std::map<std::string, ncm::SongUrl>& urls) {
    if (handles.get_count() == 0) return;
    metadb_hint_list_v3::ptr hints = metadb_hint_list_v3::create();
    if (hints.is_empty()) return;

    for (t_size i = 0; i < handles.get_count() && i < songs.size(); ++i) {
        const ncm::Song& s = *songs[i];

        file_info_impl info;

        // 标题写成「歌手 - 曲名」：播放列表默认显示的就是 %title%，
        // 这样不用改列设置也能一眼看出是哪首歌。artist / album 仍然单独保留。
        pfc::string8 title;
        if (!s.artist.empty()) {
            title = s.artist.c_str();
            title += " - ";
        }
        title += s.title.c_str();
        info.meta_set("title", title.get_ptr());

        if (!s.artist.empty()) info.meta_set("artist", s.artist.c_str());
        if (!s.album.empty()) info.meta_set("album", s.album.c_str());
        if (!s.id.empty()) info.meta_set("netease_id", s.id.c_str());
        if (s.duration_sec > 0) info.set_length(static_cast<double>(s.duration_sec));

        auto it = urls.find(s.id);
        if (it != urls.end()) {
            if (it->second.bitrate > 0) info.info_set_bitrate(it->second.bitrate / 1000);
            if (!it->second.type.empty()) info.info_set("codec", it->second.type.c_str());
        }

        hints->add_hint_forced(handles[i], info, foobar2000_io::filestats_invalid, false);
    }
    hints->on_done();
}

static void grab_now_playing(pfc::string8& title, pfc::string8& artist) {
    metadb_handle_ptr track;
    static_api_ptr_t<playback_control> pc;
    if (!pc->get_now_playing(track)) return;
    static_api_ptr_t<titleformat_compiler> tfc;
    titleformat_object::ptr script;
    if (tfc->compile(script, "%title%")) track->format_title(nullptr, title, script, nullptr);
    if (tfc->compile(script, "%artist%")) track->format_title(nullptr, artist, script, nullptr);
}

// ---------------------------------------------------------------- 后台任务
class netease_task : public threaded_process_callback {
public:
    enum t_mode { mode_daily = 0, mode_intelligence = 1 };

    explicit netease_task(t_mode mode) : m_mode(mode) {}

    void set_now_playing(const char* title, const char* artist) {
        if (title) m_title = title;
        if (artist) m_artist = artist;
    }

    void run(threaded_process_status& status, abort_callback& abort) override {
        try {
            m_cookie = ncm::normalize_cookie(cfg_cookie.get().c_str());
            if (m_cookie.empty()) {
                m_error = "还没填 MUSIC_U。\n\n设置 → 工具 → 网易云音乐 → 把浏览器 cookie 里的 MUSIC_U 粘进去。";
                return;
            }

            std::vector<ncm::Song> songs;
            std::string err;

            if (m_mode == mode_daily) {
                status.set_item("拉取每日推荐…");
                status.set_progress(10, 100);
                if (!ncm::fetch_daily(m_cookie, static_cast<int>(cfg_count.get()), songs, &err)) {
                    m_error = "每日推荐失败：" + err;
                    return;
                }
            } else {
                status.set_item("解析种子歌曲…");
                status.set_progress(10, 100);
                std::string seed;
                const int mode = static_cast<int>(cfg_seed_mode.get());
                if (mode == 1) {
                    seed = cfg_seed_song.get().c_str();
                } else if (mode == 2) {
                    std::vector<ncm::Song> tmp;
                    std::string e2;
                    if (!ncm::fetch_daily(m_cookie, 1, tmp, &e2)) {
                        m_error = "取每日推荐首曲失败：" + e2;
                        return;
                    }
                    if (tmp.empty()) {
                        m_error = "每日推荐是空的，拿不到种子歌曲。\n\n可以在设置里把「种子来源」改成手填 ID。";
                        return;
                    }
                    seed = tmp[0].id;
                } else {
                    if (m_title.get_length() == 0 && m_artist.get_length() == 0) {
                        m_error = "当前没有正在播放的歌曲。\n\n可以改设置：心动模式种子 → 手填歌曲 ID，或每日推荐首曲。";
                        return;
                    }
                    status.set_item("按当前播放歌曲搜索…");
                    if (!ncm::search_song_id(m_cookie, m_title.get_ptr(), m_artist.get_ptr(), seed, &err)) {
                        std::string fallback = cfg_seed_song.get().c_str();
                        if (fallback.empty()) {
                            m_error = "按当前歌曲搜不到：" + err +
                                      "\n\n可以在设置里把「种子来源」改成手填 ID。";
                            return;
                        }
                        seed = fallback;
                    }
                }

                std::string playlist_id = cfg_playlist.get().c_str();
                if (playlist_id.empty()) {
                    m_error = "还没填「心动模式歌单 ID」。\n\n"
                              "打开网页版网易云 → 进入任意一个自己的歌单 → 地址栏 playlist?id= 后面那串数字。";
                    return;
                }

                status.set_item("拉取心动模式…");
                status.set_progress(30, 100);
                if (!ncm::fetch_intelligence(m_cookie, seed, playlist_id, songs, &err)) {
                    m_error = "心动模式失败：" + err;
                    return;
                }
            }

            abort.check();
            m_total = songs.size();

            status.set_item("解析播放地址…");
            status.set_progress(55, 100);
            std::vector<std::string> ids;
            ids.reserve(songs.size());
            for (const auto& s : songs) ids.push_back(s.id);

            std::map<std::string, ncm::SongUrl> urls;
            std::string e3;
            if (!ncm::fetch_urls(m_cookie, ids, ncm::level_name(static_cast<int>(cfg_level.get())), urls, &e3)) {
                m_error = "取播放地址失败：" + e3;
                return;
            }
            m_ok = urls.size();
            if (m_ok == 0) {
                m_error = "所有歌曲都拿不到直链（可能全是 VIP / 版权受限）。\n\n"
                          "试着把音质调低，或登录一个有会员的账号。";
                return;
            }

            // 只保留拿到直链的歌，顺序不变；后面按这个顺序建播放列表条目和元信息
            m_urls = urls;
            m_songs.clear();
            m_songs.reserve(songs.size());
            for (const auto& s : songs) {
                auto it = urls.find(s.id);
                if (it == urls.end() || it->second.url.empty()) continue;
                m_songs.push_back(s);
            }
            status.set_progress(100, 100);
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            m_error = e.what();
        }
    }

    void on_done(ctx_t, bool aborted) override {
        if (aborted) return;
        if (!m_error.empty()) {
            popup_message::g_show(m_error.c_str(), "网易云音乐");
            return;
        }
        try {
            abort_callback_dummy aborter;
            metadb_handle_list handles;
            std::vector<const ncm::Song*> meta;

            // 直接用直链建条目：不做任何格式探测（fb2k 只在真正播放时才认格式），
            // 也就不会再出现「把 m3u 文件本身当成一个条目塞进播放列表」那种事
            auto mdb = metadb::get();
            for (const auto& s : m_songs) {
                auto it = m_urls.find(s.id);
                if (it == m_urls.end() || it->second.url.empty()) continue;
                metadb_handle_ptr h = mdb->handle_create(it->second.url.c_str(), 0);
                if (!h.is_valid()) continue;
                handles.add_item(h);
                meta.push_back(&s);
                register_cover(it->second.url, s.cover);
            }
            save_cover_db();   // 存下来，下次启动封面还在

            if (handles.get_count() == 0) {
                popup_message::g_show("生成的播放列表是空的（直链可能已失效）", "网易云音乐");
                return;
            }

            // 把接口给的元信息灌进 metadb：播放列表立刻就能显示「歌手 - 曲名」，
            // 属性页里有标题 / 艺术家 / 专辑 / 时长 / 码率
            apply_metadata(handles, meta, m_urls);

            // create_playlist_ex 只在 playlist_manager_v4 及以上，基类里没有
            auto pm = playlist_manager_v4::get();
            t_size target = pfc::infinite_size;

            if (cfg_newlist.get() != 0) {
                pfc::string8 name = "网易云 ";
                name += (m_mode == mode_daily) ? "每日推荐" : "心动模式";
                target = pm->create_playlist_ex(name.get_ptr(), ~0, pfc::infinite_size, handles, nullptr, aborter);
            } else {
                t_size active = pm->get_active_playlist();
                if (active == pfc::infinite_size) {
                    target = pm->create_playlist_ex("网易云", ~0, pfc::infinite_size, handles, nullptr, aborter);
                } else {
                    pm->playlist_insert_items(active, pm->playlist_get_item_count(active), handles,
                                              pfc::bit_array_false());
                    target = active;
                }
            }

            if (target != pfc::infinite_size) pm->set_active_playlist(target);

            console::printf("foo_netease: 加入 %u 首（共 %u 首，%u 首拿到直链）",
                            static_cast<unsigned>(handles.get_count()),
                            static_cast<unsigned>(m_total), static_cast<unsigned>(m_ok));
        } catch (const std::exception& e) {
            popup_message::g_show(e.what(), "网易云音乐");
        }
    }

private:
    t_mode m_mode;
    std::string m_cookie;
    std::string m_error;
    pfc::string8 m_title;
    pfc::string8 m_artist;
    std::vector<ncm::Song> m_songs;               // 拿到直链的歌，按播放顺序
    std::map<std::string, ncm::SongUrl> m_urls;   // 歌曲 id -> 直链 + 码率/格式
    size_t m_total = 0;
    size_t m_ok = 0;
};

// ---------------------------------------------------------------- 菜单
static constexpr GUID guid_menu_group = {0xa4f1c8d2, 0x3b60, 0x4e57, {0x8c, 0x19, 0x7e, 0x25, 0xb4, 0x60, 0xda, 0x13}};
static constexpr GUID guid_cmd_daily = {0x5d2e7b41, 0xc804, 0x4a93, {0x9f, 0x36, 0x12, 0x8b, 0x70, 0xe5, 0x4c, 0xa7}};
static constexpr GUID guid_cmd_intel = {0x8b3f0e96, 0x7a25, 0x4d18, {0xb1, 0x48, 0x63, 0xd0, 0x9a, 0x27, 0x5e, 0xc2}};

static mainmenu_group_popup_factory g_menu_group(guid_menu_group, mainmenu_groups::file_add,
                                                 mainmenu_commands::sort_priority_dontcare,
                                                 "网易云音乐");

class netease_menu : public mainmenu_commands {
public:
    enum { cmd_daily = 0, cmd_intel, cmd_total };

    t_uint32 get_command_count() override { return cmd_total; }

    GUID get_command(t_uint32 index) override {
        switch (index) {
            case cmd_daily: return guid_cmd_daily;
            case cmd_intel: return guid_cmd_intel;
            default: uBugCheck();
        }
    }

    void get_name(t_uint32 index, pfc::string_base& out) override {
        switch (index) {
            case cmd_daily: out = "添加每日推荐"; break;
            case cmd_intel: out = "添加心动模式"; break;
            default: uBugCheck();
        }
    }

    bool get_description(t_uint32 index, pfc::string_base& out) override {
        switch (index) {
            case cmd_daily:
                out = "拉取你的网易云每日推荐，加入当前播放列表";
                return true;
            case cmd_intel:
                out = "以当前播放歌曲（或设置里的种子）生成心动模式队列";
                return true;
            default:
                return false;
        }
    }

    GUID get_parent() override { return guid_menu_group; }

    void execute(t_uint32 index, service_ptr_t<service_base>) override {
        pfc::string8 title, artist;
        grab_now_playing(title, artist);

        service_ptr_t<netease_task> task = new service_impl_t<netease_task>(
            index == cmd_daily ? netease_task::mode_daily : netease_task::mode_intelligence);
        task->set_now_playing(title.get_ptr(), artist.get_ptr());

        threaded_process::g_run_modeless(
            task, threaded_process::flag_show_progress | threaded_process::flag_show_item,
            core_api::get_main_window(),
            index == cmd_daily ? "正在拉取每日推荐…" : "正在拉取心动模式…");
    }
};

static mainmenu_commands_factory_t<netease_menu> g_menu_factory;

// ---------------------------------------------------------------- 设置页
// 纯 Win32 对话框（不用 ATL/WTL）。fb2k 的 helpers 头依赖 WTL，而官方 SDK 并不带
// WTL、ATL 的 include/lib 也不在 MSBuild 默认路径里，索性自己写 DialogProc，
// 这样编译只需要 MSVC + SDK。
class netease_prefs : public preferences_page_instance {
public:
    netease_prefs(fb2k::hwnd_t parent, preferences_page_callback::ptr callback) : m_callback(callback) {
        m_hwnd = CreateDialogParam(core_api::get_my_instance(), MAKEINTRESOURCE(IDD_PREFS),
                                   parent, &netease_prefs::dlg_proc,
                                   reinterpret_cast<LPARAM>(this));
    }

    ~netease_prefs() {
        if (m_hwnd) DestroyWindow(m_hwnd);
    }

    t_uint32 get_state() override {
        // dark_mode_supported 必须报，否则暗色主题下这一页会是刺眼的白底，
        // 跟参数选项里其他页不一致。
        t_uint32 state = preferences_state::resettable | preferences_state::dark_mode_supported;
        if (has_changed()) state |= preferences_state::changed;
        return state;
    }

    void apply() override {
        cfg_cookie = get_text(IDC_EDIT_COOKIE).get_ptr();
        cfg_playlist = get_text(IDC_EDIT_PLAYLIST).get_ptr();
        cfg_seed_song = get_text(IDC_EDIT_SEEDID).get_ptr();
        cfg_seed_mode = combo_sel(IDC_COMBO_SEED);
        cfg_level = combo_sel(IDC_COMBO_LEVEL);
        cfg_count = static_cast<int64_t>(GetDlgItemInt(m_hwnd, IDC_EDIT_COUNT, nullptr, FALSE));
        if (cfg_count.get() <= 0) cfg_count = 30;
        cfg_newlist = (IsDlgButtonChecked(m_hwnd, IDC_CHECK_NEW) == BST_CHECKED) ? 1 : 0;
        m_callback->on_state_changed();
    }

    void reset() override {
        SetDlgItemText(m_hwnd, IDC_EDIT_COOKIE, L"");
        SetDlgItemText(m_hwnd, IDC_EDIT_PLAYLIST, L"");
        SetDlgItemText(m_hwnd, IDC_EDIT_SEEDID, L"");
        SetDlgItemInt(m_hwnd, IDC_EDIT_COUNT, 30, FALSE);
        combo_set(IDC_COMBO_SEED, 0);
        combo_set(IDC_COMBO_LEVEL, 2);
        CheckDlgButton(m_hwnd, IDC_CHECK_NEW, BST_UNCHECKED);
        m_callback->on_state_changed();
    }

    fb2k::hwnd_t get_wnd() override { return m_hwnd; }

private:
    HWND m_hwnd = nullptr;
    const preferences_page_callback::ptr m_callback;
    fb2k::CCoreDarkModeHooks m_dark;   // 必须跟着对话框对象一起活着
    int m_unit_x = 0;                  // 4 个对话框单位 = 多少像素（横向）
    int m_unit_y = 0;                  // 8 个对话框单位 = 多少像素（纵向）

    static INT_PTR CALLBACK dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_INITDIALOG) {
            auto* self = reinterpret_cast<netease_prefs*>(lp);
            self->m_hwnd = hwnd;
            SetWindowLongPtr(hwnd, DWLP_USER, static_cast<LONG_PTR>(lp));
            self->on_init();
            return TRUE;
        }
        auto* self = reinterpret_cast<netease_prefs*>(GetWindowLongPtr(hwnd, DWLP_USER));
        if (!self) return FALSE;
        if (msg == WM_SIZE) {
            // 参数选项面板会把这个子页拉成自己的大小，这里按实际宽度重新排版，
            // 否则模板比面板宽的部分就被裁掉了
            self->layout(static_cast<int>(LOWORD(lp)), static_cast<int>(HIWORD(lp)));
            return TRUE;
        }
        if (msg == WM_COMMAND) {
            self->on_command(static_cast<int>(LOWORD(wp)), static_cast<int>(HIWORD(wp)));
            return TRUE;
        }
        if (msg == WM_NCDESTROY) {
            // fb2k 会先销毁窗口再释放对象，这里把句柄清掉，析构时就不会重复 DestroyWindow
            SetWindowLongPtr(hwnd, DWLP_USER, 0);
            self->m_hwnd = nullptr;
        }
        return FALSE;
    }

    void on_init() {
        // 让这一页跟随 fb2k 的亮/暗主题（v2.0 以前的版本里这个是空操作）
        m_dark.AddDialogWithControls(m_hwnd);

        // 量一下当前字体/DPI 下「1 个对话框单位」是多少像素，
        // 后面排版全部用 DLU 写，换算交给 MapDialogRect，换 DPI 不会错位
        RECT unit = {0, 0, 4, 8};
        MapDialogRect(m_hwnd, &unit);
        m_unit_x = unit.right > 0 ? unit.right : 4;
        m_unit_y = unit.bottom > 0 ? unit.bottom : 8;

        // 中文文案在这里设置，.rc 里保持纯 ASCII，避免编码问题
        SetDlgItemText(m_hwnd, IDC_STATIC_COOKIE, L"MUSIC_U（浏览器 cookie 里的值）");
        SetDlgItemText(m_hwnd, IDC_STATIC_HINT,
                       L"只填值即可，会自动补 os=pc。留空则无法拉取。");
        SetDlgItemText(m_hwnd, IDC_STATIC_PLAYLIST, L"心动模式歌单 ID");
        SetDlgItemText(m_hwnd, IDC_STATIC_SEED, L"心动模式种子来源");
        SetDlgItemText(m_hwnd, IDC_STATIC_SEEDID, L"备用种子歌曲 ID");
        SetDlgItemText(m_hwnd, IDC_STATIC_COUNT, L"每日推荐数量");
        SetDlgItemText(m_hwnd, IDC_STATIC_LEVEL, L"音质");
        SetDlgItemText(m_hwnd, IDC_CHECK_NEW, L"新建播放列表（不勾选则追加到当前列表）");

        set_text(IDC_EDIT_COOKIE, cfg_cookie.get().c_str());
        set_text(IDC_EDIT_PLAYLIST, cfg_playlist.get().c_str());
        set_text(IDC_EDIT_SEEDID, cfg_seed_song.get().c_str());
        SetDlgItemInt(m_hwnd, IDC_EDIT_COUNT, static_cast<UINT>(cfg_count.get()), FALSE);

        combo_add(IDC_COMBO_SEED, L"当前播放歌曲（自动搜 ID）");
        combo_add(IDC_COMBO_SEED, L"手填歌曲 ID");
        combo_add(IDC_COMBO_SEED, L"每日推荐第一首");
        combo_set(IDC_COMBO_SEED, static_cast<int>(cfg_seed_mode.get()));

        combo_add(IDC_COMBO_LEVEL, L"标准 standard");
        combo_add(IDC_COMBO_LEVEL, L"较高 higher");
        combo_add(IDC_COMBO_LEVEL, L"极高 exhigh");
        combo_add(IDC_COMBO_LEVEL, L"无损 lossless");
        combo_set(IDC_COMBO_LEVEL, static_cast<int>(cfg_level.get()));

        CheckDlgButton(m_hwnd, IDC_CHECK_NEW, cfg_newlist.get() != 0 ? BST_CHECKED : BST_UNCHECKED);

        // 模板尺寸和面板不一致时先按客户区排一次（之后由 WM_SIZE 接管）
        RECT rc;
        GetClientRect(m_hwnd, &rc);
        layout(rc.right, rc.bottom);
    }

    // ---- 排版：全部用对话框单位（DLU）描述，运行时换算成像素 ----
    int px_x(int dlu) const { return m_unit_x > 0 ? MulDiv(dlu, m_unit_x, 4) : dlu * 2; }
    int px_y(int dlu) const { return m_unit_y > 0 ? MulDiv(dlu, m_unit_y, 8) : dlu * 2; }

    void place(int id, int x, int y, int w, int h) {
        HWND c = GetDlgItem(m_hwnd, id);
        if (!c) return;
        SetWindowPos(c, nullptr, px_x(x), px_y(y), px_x(w), px_y(h),
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void layout(int cx, int cy) {
        (void)cy;
        if (!m_hwnd || m_unit_x <= 0) return;

        // 客户区宽度换回 DLU，所有控件按这个宽度重新摆
        int w = MulDiv(cx, 4, m_unit_x);
        if (w < 200) w = 200;   // 面板再窄也不再压，宁可留点横向空白

        const int M = 10;                     // 左右边距
        const int gap = 15;                   // 两列之间的间隔
        int colW = (w - M * 2 - gap) / 2;
        if (colW < 70) colW = 70;
        const int rightX = M + colW + gap;
        const int fullW = w - M * 2;

        place(IDC_STATIC_COOKIE, M, 8, fullW, 9);
        place(IDC_EDIT_COOKIE, M, 19, fullW, 13);
        place(IDC_STATIC_HINT, M, 35, fullW, 18);

        place(IDC_STATIC_PLAYLIST, M, 58, colW, 9);
        place(IDC_EDIT_PLAYLIST, M, 69, colW, 13);

        place(IDC_STATIC_SEED, M, 88, colW, 9);
        place(IDC_COMBO_SEED, M, 99, colW, 100);
        place(IDC_STATIC_SEEDID, rightX, 88, colW, 9);
        place(IDC_EDIT_SEEDID, rightX, 99, colW, 13);

        place(IDC_STATIC_COUNT, M, 118, 55, 9);
        place(IDC_EDIT_COUNT, M, 129, 55, 13);
        place(IDC_STATIC_LEVEL, 75, 118, 55, 9);
        place(IDC_COMBO_LEVEL, 75, 129, 110, 100);

        place(IDC_CHECK_NEW, M, 152, fullW, 10);
    }

    void on_command(int id, int code) {
        switch (id) {
            case IDC_EDIT_COOKIE:
            case IDC_EDIT_PLAYLIST:
            case IDC_EDIT_SEEDID:
            case IDC_EDIT_COUNT:
                if (code == EN_CHANGE) m_callback->on_state_changed();
                break;
            case IDC_COMBO_SEED:
            case IDC_COMBO_LEVEL:
                if (code == CBN_SELCHANGE) m_callback->on_state_changed();
                break;
            case IDC_CHECK_NEW:
                if (code == BN_CLICKED) m_callback->on_state_changed();
                break;
            default:
                break;
        }
    }

    void set_text(int id, const char* utf8) {
        std::wstring w = utf8_to_utf16(utf8);
        SetDlgItemText(m_hwnd, id, w.c_str());
    }

    pfc::string8 get_text(int id) {
        wchar_t buf[8192] = {0};
        int len = static_cast<int>(GetDlgItemText(m_hwnd, id, buf, 8191));
        std::string s = utf16_to_utf8(buf, len);
        return pfc::string8(s.c_str());
    }

    int combo_sel(int id) {
        LRESULT r = SendDlgItemMessage(m_hwnd, id, CB_GETCURSEL, 0, 0);
        return r < 0 ? 0 : static_cast<int>(r);
    }

    void combo_set(int id, int index) {
        SendDlgItemMessage(m_hwnd, id, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
    }

    void combo_add(int id, const wchar_t* text) {
        SendDlgItemMessage(m_hwnd, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    }

    bool has_changed() {
        if (get_text(IDC_EDIT_COOKIE) != cfg_cookie.get()) return true;
        if (get_text(IDC_EDIT_PLAYLIST) != cfg_playlist.get()) return true;
        if (get_text(IDC_EDIT_SEEDID) != cfg_seed_song.get()) return true;
        if (combo_sel(IDC_COMBO_SEED) != cfg_seed_mode.get()) return true;
        if (combo_sel(IDC_COMBO_LEVEL) != cfg_level.get()) return true;
        if (static_cast<int64_t>(GetDlgItemInt(m_hwnd, IDC_EDIT_COUNT, nullptr, FALSE)) != cfg_count.get()) return true;
        if ((IsDlgButtonChecked(m_hwnd, IDC_CHECK_NEW) == BST_CHECKED) != (cfg_newlist.get() != 0)) return true;
        return false;
    }
};

class netease_prefs_page : public preferences_page_v3 {
public:
    const char* get_name() override { return "网易云音乐"; }

    GUID get_guid() override {
        return GUID{0xd9a4c51b, 0x62f8, 0x4b30, {0x87, 0x4e, 0x15, 0x9c, 0x2a, 0x63, 0xb8, 0x0d}};
    }

    GUID get_parent_guid() override { return preferences_page::guid_tools; }

    preferences_page_instance::ptr instantiate(fb2k::hwnd_t parent,
                                               preferences_page_callback::ptr callback) override {
        return new service_impl_t<netease_prefs>(parent, callback);
    }
};

static preferences_page_factory_t<netease_prefs_page> g_prefs_factory;
