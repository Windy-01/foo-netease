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

#include <algorithm>   // std::shuffle / std::min
#include <cstdio>   // swprintf_s
#include <cstdlib>  // atoi
#include <cstring>
#include <map>
#include <mutex>
#include <random>   // std::mt19937（心动模式替代方案里打乱歌单）
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../core/netease_core.h"
#include "resource.h"

using namespace cfg_var_modern;

DECLARE_COMPONENT_VERSION("网易云音乐 每日推荐/心动模式", "1.7",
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
static constexpr GUID guid_cfg_track_db = {0x6a1d47e2, 0x0b93, 0x4c58, {0x9e, 0x72, 0x3a, 0xd6, 0x15, 0x8f, 0xc0, 0x47}};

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

// ---------------------------------------------------------------- 歌曲库 / 输入插件 / 封面
// 关键设计：播放列表条目的路径不是网易云的裸直链，而是我们自己的 netease://song/<id>。
// 这样 fb2k 取元信息、取封面、解码都必须经过下面注册的 input 插件：
//   - 元信息由 get_info 返回，永远不会被流里的（通常是空的）标签覆盖；
//   - 封面由同一个 input 提供，不再依赖 album_art 管线对远程路径的处理；
//   - 解码时把 netease:// 翻译回真实直链，再交给 fb2k 自带的 http 输入（flag_redirect）。
static std::mutex g_db_lock;
static std::once_flag g_db_once;
static cfg_string cfg_track_db(guid_cfg_track_db, "");

struct TrackRec {
    std::string id, url, title, artist, album, cover, codec;
    std::string lyrics;   // LRC 文本（带时间轴），可能为空
    int duration = 0;     // 秒
    int bitrate = 0;      // bps
};

static std::map<std::string, TrackRec> g_db;              // id -> 记录
static std::map<std::string, std::string> g_cover_cache;  // 封面地址 -> 图片字节

static const char kTrackScheme[] = "netease://song/";

static std::string make_track_path(const std::string& id) { return std::string(kTrackScheme) + id; }

static bool parse_track_path(const char* path, std::string& id) {
    if (!path) return false;
    const size_t n = sizeof(kTrackScheme) - 1;
    if (strncmp(path, kTrackScheme, n) != 0) return false;
    id = path + n;
    return !id.empty();
}

// 制表符/换行会把配置里的行格式搞坏，存之前先替换掉
static std::string one_line(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    }
    return out;
}

// 歌词是多行的，不能像 one_line 那样压平，改成转义：\ -> \\，换行 -> \n，制表 -> \t
static std::string escape_multiline(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 32);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': break;              // CRLF 的 CR 直接丢掉
            case '\t': out += "\\t";  break;
            default:   out.push_back(c);   break;
        }
    }
    return out;
}

static std::string unescape_multiline(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            out.push_back(s[i]);
            continue;
        }
        char n = s[++i];
        if (n == 'n') out.push_back('\n');
        else if (n == 't') out.push_back('\t');
        else if (n == '\\') out.push_back('\\');
        else { out.push_back('\\'); out.push_back(n); }   // 不认识的转义原样留着
    }
    return out;
}

// cfg_var 不能在静态初始化阶段读，所以延迟到第一次用到时
static void db_load() {
    std::call_once(g_db_once, [] {
        std::string raw = cfg_track_db.get().c_str();
        std::lock_guard<std::mutex> guard(g_db_lock);
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t nl = raw.find('\n', pos);
            std::string line = raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = (nl == std::string::npos) ? raw.size() : nl + 1;

            std::vector<std::string> f;
            size_t start = 0;
            for (;;) {
                size_t tab = line.find('\t', start);
                f.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
                if (tab == std::string::npos) break;
                start = tab + 1;
            }
            if (f.size() < 9 || f[0].empty()) continue;   // 旧格式/坏行直接跳过

            TrackRec r;
            r.id = f[0];
            r.url = f[1];
            r.title = f[2];
            r.artist = f[3];
            r.album = f[4];
            r.duration = atoi(f[5].c_str());
            r.bitrate = atoi(f[6].c_str());
            r.codec = f[7];
            r.cover = f[8];
            if (f.size() > 9) r.lyrics = unescape_multiline(f[9]);
            g_db[r.id] = r;
        }
    });
}

// 一条记录大概占多少字节（估个近似值就够了，只用来控制配置项大小）
static size_t rec_bytes(const TrackRec& r) {
    return r.id.size() + r.url.size() + r.title.size() + r.artist.size() +
           r.album.size() + r.codec.size() + r.cover.size() + r.lyrics.size() + 32;
}

// keep 指向本次刚写入的记录：库太大时只淘汰这批以外的旧记录，
// 不能整个 clear()，否则刚加的也跟着没了。
// 带歌词之后单条能到几 KB，所以除了条数还要卡总字节数，别把 foobar 配置撑爆。
static void db_save(const std::vector<TrackRec>* keep = nullptr) {
    db_load();   // 保险：别在还没载入时把配置写成空的
    std::string s;
    {
        std::lock_guard<std::mutex> guard(g_db_lock);

        const size_t kMaxCount = 600;
        const size_t kMaxBytes = 1200 * 1024;

        size_t total = 0;
        for (const auto& kv : g_db) total += rec_bytes(kv.second);

        if (keep && (g_db.size() > kMaxCount || total > kMaxBytes)) {
            std::set<std::string> keepIds;
            for (const auto& r : *keep) keepIds.insert(r.id);
            for (auto it = g_db.begin();
                 it != g_db.end() && (g_db.size() > kMaxCount || total > kMaxBytes);) {
                if (keepIds.find(it->first) != keepIds.end()) {
                    ++it;
                    continue;
                }
                size_t n = rec_bytes(it->second);
                total = (total > n) ? total - n : 0;
                it = g_db.erase(it);
            }
        }

        s.reserve(g_db.size() * 160);
        for (const auto& kv : g_db) {
            const TrackRec& r = kv.second;
            s += one_line(r.id);      s += '\t';
            s += one_line(r.url);     s += '\t';
            s += one_line(r.title);   s += '\t';
            s += one_line(r.artist);  s += '\t';
            s += one_line(r.album);   s += '\t';
            s += std::to_string(r.duration); s += '\t';
            s += std::to_string(r.bitrate);  s += '\t';
            s += one_line(r.codec);   s += '\t';
            s += one_line(r.cover);   s += '\t';
            s += escape_multiline(r.lyrics); s += '\n';
        }
    }
    cfg_track_db = s.c_str();
}

static bool db_get(const std::string& id, TrackRec& out) {
    db_load();
    std::lock_guard<std::mutex> guard(g_db_lock);
    auto it = g_db.find(id);
    if (it == g_db.end()) return false;
    out = it->second;
    return true;
}

static void db_put(const TrackRec& r) {
    db_load();
    std::lock_guard<std::mutex> guard(g_db_lock);
    g_db[r.id] = r;
}

// 记录 -> fb2k 的 file_info。标题只放歌名：播放列表默认列显示的就是 %title%，
// 歌手单独放在 artist 里，想要「歌手 - 曲名」可以用列格式 %artist% - %title%。
static void fill_info(const TrackRec& r, file_info& info) {
    info.meta_set("title", r.title.c_str());
    if (!r.artist.empty()) info.meta_set("artist", r.artist.c_str());
    if (!r.album.empty()) info.meta_set("album", r.album.c_str());
    if (!r.id.empty()) info.meta_set("netease_id", r.id.c_str());
    if (r.duration > 0) info.set_length(static_cast<double>(r.duration));
    if (r.bitrate > 0) info.info_set_bitrate(r.bitrate / 1000);
    if (!r.codec.empty()) info.info_set("codec", r.codec.c_str());
    // 歌词走标准标签名 LYRICS：属性页能直接看到，
    // foo_uie_lyrics3 / ESLyric 之类也会读 %LYRICS% 并按时间轴同步
    if (!r.lyrics.empty()) info.meta_set("LYRICS", r.lyrics.c_str());
}

// 网易云图床支持 ?param=WxH 缩放，没必要拉原图
static std::string cover_thumb_url(const std::string& url) {
    if (url.find("music.126.net") == std::string::npos) return url;
    return url + (url.find('?') == std::string::npos ? "?param=300y300" : "&param=300y300");
}

// ---------------------------------------------------------------- 输入插件
// 只做三件事：认出 netease://song/<id>、给出元信息、解码时转交真实直链。
// 因为条目路径不是 http，fb2k 的「流里的空标签覆盖元信息」这条路根本走不到。
class netease_info_reader : public input_info_reader {
public:
    explicit netease_info_reader(const TrackRec& r) { fill_info(r, m_info); }

    t_uint32 get_subsong_count() override { return 1; }
    t_uint32 get_subsong(t_uint32) override { return 0; }

    void get_info(t_uint32, file_info& out, abort_callback& abort) override {
        abort.check();
        out.copy(m_info);
    }

    t_filestats get_file_stats(abort_callback&) override { return foobar2000_io::filestats_invalid; }

private:
    file_info_impl m_info;
};

// 写标签。条目不是本地文件，写不进「文件」，但可以写进我们自己的歌曲库 ——
// 对用户来说语义是等价的（属性页改标题、歌词组件存歌词都能落下来）。
//
// 之前这里是直接 throw exception_tagging_unsupported()，out 保持空指针。
// 结果 ESLyric 之类探测「能不能写标签」时拿到空实例，foobar2000 里就出现了
// 空指针虚调用崩溃（failure_00000005.txt，foobar2000+18F810）。所以改成正常返回。
class netease_info_writer : public input_info_writer {
public:
    explicit netease_info_writer(const TrackRec& r) : m_rec(r) { fill_info(r, m_info); }

    t_uint32 get_subsong_count() override { return 1; }
    t_uint32 get_subsong(t_uint32) override { return 0; }

    void get_info(t_uint32, file_info& out, abort_callback& abort) override {
        abort.check();
        out.copy(m_info);
    }

    t_filestats get_file_stats(abort_callback&) override { return foobar2000_io::filestats_invalid; }

    void set_info(t_uint32, const file_info& info, abort_callback&) override { m_info.copy(info); }

    void commit(abort_callback&) override {
        // 只回写我们存得下的字段；字段不存在就保持原值，别把信息清空
        overwrite("title", m_rec.title);
        overwrite("artist", m_rec.artist);
        overwrite("album", m_rec.album);
        overwrite("LYRICS", m_rec.lyrics);
        db_put(m_rec);
        db_save();
        console::printf("foo_netease: 已更新《%s》的标签（存进歌曲库）", m_rec.title.c_str());
    }

private:
    TrackRec m_rec;
    file_info_impl m_info;

    void overwrite(const char* name, std::string& field) {
        const char* v = m_info.meta_get(name, 0);
        if (v) field = v;
    }
};

// 网易云的直链几小时就过期，隔天再播必然失效。这里拿 cookie 现取一条新的，
// 顺便把新地址写回歌曲库（只写内存，落盘留给下次「添加每日推荐」时一起做，
// 避免在解码线程里改配置）。
static std::string refresh_url(const std::string& id) {
    std::string cookie = ncm::normalize_cookie(cfg_cookie.get().c_str());
    if (cookie.empty()) return std::string();

    std::vector<std::string> ids(1, id);
    std::map<std::string, ncm::SongUrl> got;
    std::string err;
    if (!ncm::fetch_urls(cookie, ids, ncm::level_name(static_cast<int>(cfg_level.get())), got, &err))
        return std::string();

    auto it = got.find(id);
    if (it == got.end() || it->second.url.empty()) return std::string();

    TrackRec r;
    if (db_get(id, r)) {
        r.url = it->second.url;
        if (it->second.bitrate > 0) r.bitrate = it->second.bitrate;
        if (!it->second.type.empty()) r.codec = it->second.type;
        db_put(r);
    }
    return it->second.url;
}

// 包一层解码器。真正解码交给 fb2k 自带的 http 输入，但「这条曲目是什么」必须由
// 我们回答：直接把 http decoder 交出去的话，它的 get_info() 返回的是临时流文件里
// （通常是空）的标签，fb2k 拿它把 metadb 覆盖掉 —— 表现就是一按播放标题/歌手全没了，
// 属性页里也跟着空。同理 get_dynamic_info_track() 会回报流里的空信息，也要挡掉。
class netease_decoder : public input_decoder_v5 {
public:
    netease_decoder(input_decoder::ptr inner, const TrackRec& r) : m_inner(inner) { fill_info(r, m_info); }

    // ---- input_info_reader：元信息一律用我们的 ----
    t_uint32 get_subsong_count() override { return 1; }
    t_uint32 get_subsong(t_uint32) override { return 0; }

    void get_info(t_uint32, file_info& out, abort_callback& abort) override {
        abort.check();
        out.copy(m_info);
    }

    t_filestats get_file_stats(abort_callback&) override { return foobar2000_io::filestats_invalid; }

    // ---- input_decoder：转发给内层 ----
    void initialize(t_uint32 subsong, unsigned flags, abort_callback& abort) override {
        m_inner->initialize(subsong, flags, abort);
    }
    bool run(audio_chunk& chunk, abort_callback& abort) override { return m_inner->run(chunk, abort); }
    void seek(double seconds, abort_callback& abort) override { m_inner->seek(seconds, abort); }
    bool can_seek() override { return m_inner->can_seek(); }
    void on_idle(abort_callback& abort) override { m_inner->on_idle(abort); }

    // 关键：一律说「没有动态信息」，别让流里的东西改写显示
    bool get_dynamic_info(file_info&, double&) override { return false; }
    bool get_dynamic_info_track(file_info&, double&) override { return false; }
    void poll_live_info(pfc::list_base_t<input_live_info_t>& ret, abort_callback&) override { ret.remove_all(); }

    // ---- 可选接口：内层支持就转发 ----
    bool run_raw(audio_chunk& chunk, mem_block_container& raw, abort_callback& abort) override {
        service_ptr_t<input_decoder_v2> v2;
        if (!m_inner->service_query_t(v2)) throw pfc::exception_not_implemented();
        return v2->run_raw(chunk, raw, abort);
    }

    void set_logger(event_logger::ptr logger) override {
        service_ptr_t<input_decoder_v2> v2;
        if (m_inner->service_query_t(v2)) v2->set_logger(logger);
    }

    void set_pause(bool paused) override {
        service_ptr_t<input_decoder_v3> v3;
        if (m_inner->service_query_t(v3)) v3->set_pause(paused);
    }

    bool flush_on_pause() override {
        service_ptr_t<input_decoder_v3> v3;
        return m_inner->service_query_t(v3) && v3->flush_on_pause();
    }

    size_t extended_param(const GUID& type, size_t arg1, void* arg2, size_t arg2size) override {
        service_ptr_t<input_decoder_v4> v4;
        if (!m_inner->service_query_t(v4)) return 0;
        return v4->extended_param(type, arg1, arg2, arg2size);
    }

private:
    input_decoder::ptr m_inner;
    file_info_impl m_info;
};

class netease_input : public input_entry {
public:
    bool is_our_content_type(const char*) override { return false; }

    bool is_our_path(const char* path, const char*) override {
        std::string id;
        return parse_track_path(path, id);
    }

    void open_for_decoding(service_ptr_t<input_decoder>& out, service_ptr_t<file>, const char* path,
                           abort_callback& abort) override {
        TrackRec r;
        if (!lookup(path, r)) throw exception_io_not_found();

        service_ptr_t<input_decoder> inner;
        try {
            // from_redirect = true，否则又会转回我们自己，死循环
            input_entry::g_open_for_decoding(inner, nullptr, r.url.c_str(), abort, true);
        } catch (const exception_aborted&) {
            throw;
        } catch (...) {
            // 多半是直链过期了，换一条新的再试
            std::string fresh = refresh_url(r.id);
            if (fresh.empty()) throw exception_io_not_found();
            input_entry::g_open_for_decoding(inner, nullptr, fresh.c_str(), abort, true);
        }

        // 必须包一层：内层解码器的 get_info() 会给回流里的空标签
        out = new service_impl_t<netease_decoder>(inner, r);
    }

    void open_for_info_read(service_ptr_t<input_info_reader>& out, service_ptr_t<file>, const char* path,
                            abort_callback& abort) override {
        abort.check();
        TrackRec r;
        if (!lookup(path, r)) throw exception_io_not_found();
        out = new service_impl_t<netease_info_reader>(r);
    }

    void open_for_info_write(service_ptr_t<input_info_writer>& out, service_ptr_t<file>, const char* path,
                             abort_callback& abort) override {
        abort.check();
        TrackRec r;
        if (!lookup(path, r)) throw exception_io_not_found();
        out = new service_impl_t<netease_info_writer>(r);
    }

    void get_extended_data(service_ptr_t<file>, const playable_location&, const GUID&,
                           mem_block_container& out, abort_callback&) override {
        out.reset();
    }

    unsigned get_flags() override { return flag_redirect; }

private:
    static bool lookup(const char* path, TrackRec& out) {
        std::string id;
        if (!parse_track_path(path, id)) return false;
        return db_get(id, out);
    }
};

static service_factory_single_t<netease_input> g_input_factory;

// ---------------------------------------------------------------- 封面
// 条目路径是 netease://song/<id>，所以这里能稳稳地认领，不会被当成「远程路径不提供封面」。
class netease_art_extractor : public album_art_extractor {
public:
    bool is_our_path(const char* path, const char*) override {
        std::string id;
        if (!parse_track_path(path, id)) return false;
        TrackRec r;
        return db_get(id, r) && !r.cover.empty();
    }

    album_art_extractor_instance_ptr open(file_ptr, const char* path, abort_callback& abort) override {
        service_ptr_t<album_art_extractor_instance_simple> inst =
            new service_impl_t<album_art_extractor_instance_simple>();

        std::string id;
        TrackRec r;
        // 不认识就返回空实例（等于「没有封面」），不会打断别的提取器
        if (!parse_track_path(path, id) || !db_get(id, r) || r.cover.empty()) return inst;

        std::string bytes;
        {
            std::lock_guard<std::mutex> guard(g_db_lock);
            auto it = g_cover_cache.find(r.cover);
            if (it != g_cover_cache.end()) bytes = it->second;
        }
        if (bytes.empty()) {
            std::string err;
            if (!ncm::http_get(cover_thumb_url(r.cover), bytes, &err) || bytes.empty()) {
                console::printf("foo_netease: 取封面失败（%s）", err.c_str());
                return inst;
            }
            std::lock_guard<std::mutex> guard(g_db_lock);
            g_cover_cache[r.cover] = bytes;
        }

        abort.check();
        inst->set(album_art_ids::cover_front, album_art_data_impl::g_create(bytes.data(), bytes.size()));
        return inst;
    }
};

static service_factory_single_t<netease_art_extractor> g_art_factory;

// 把元信息灌进 metadb，让播放列表一加进来就显示歌名，
// 属性页里立刻有标题 / 艺术家 / 专辑 / 时长 / 码率，不用等 fb2k 异步读一遍。
// fresh = true：这份信息就是「从文件里读到的」，后面不会被重新读取覆盖掉。
static void apply_metadata(const metadb_handle_list& handles, const std::vector<TrackRec>& recs) {
    if (handles.get_count() == 0) return;
    metadb_hint_list_v3::ptr hints = metadb_hint_list_v3::create();
    if (hints.is_empty()) return;

    for (t_size i = 0; i < handles.get_count() && i < recs.size(); ++i) {
        file_info_impl info;
        fill_info(recs[i], info);
        hints->add_hint_forced(handles[i], info, foobar2000_io::filestats_invalid, true);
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

// ---------------------------------------------------------------- 心动模式替代方案
// 官方的 /api/playmode/intelligence/list 实测只认「我喜欢的音乐」
// （playlist.specialType == 5）：普通歌单、官方榜单统统回 code=400「不支持该歌单类型」。
// 所以普通歌单走这条路：从歌单里随机取几首当种子，每首扩散 5 首相似歌曲
// （/api/v1/discovery/simiSong 一次固定给 5 首，limit/offset 都不生效），
// 再按「1 首歌单原曲 + 2 首相似」交错，凑够 want 首。
static bool build_simi_queue(const std::string& cookie, const std::string& playlist_id, int want,
                             std::vector<ncm::Song>& out, std::string* err, abort_callback& abort) {
    out.clear();
    if (want <= 0) want = 30;
    const size_t target = static_cast<size_t>(want);

    std::vector<ncm::Song> pool;
    if (!ncm::fetch_playlist(cookie, playlist_id, pool, err)) return false;

    // 打乱，每次点出来不一样（用 random_device，不依赖 GetTickCount64 的 SDK 版本宏）
    std::mt19937 rng(std::random_device{}());
    std::shuffle(pool.begin(), pool.end(), rng);

    // 至少 1/4 来自歌单原曲，剩下靠相似歌曲扩散
    const size_t base = (std::min)(target / 4 + 1, pool.size());
    size_t seed_count = (target > base) ? (target - base + 4) / 5 : 1;   // 每个种子平均给 5 首
    if (seed_count < 2) seed_count = 2;
    if (seed_count > 8) seed_count = 8;                                  // 别把接口打太多
    if (seed_count > pool.size()) seed_count = pool.size();

    std::set<std::string> seen;
    std::vector<ncm::Song> from_pl, from_simi;
    auto take = [&](const ncm::Song& s, std::vector<ncm::Song>& dst) {
        if (s.id.empty() || s.title.empty()) return;
        if (!seen.insert(s.id).second) return;   // 同一首歌别重复进队列
        dst.push_back(s);
    };

    for (size_t i = 0; i < base; ++i) take(pool[i], from_pl);

    for (size_t i = 0; i < seed_count; ++i) {
        abort.check();
        std::vector<ncm::Song> simi;
        std::string e2;
        // 某一首扩散失败就跳过，不影响整体
        if (!ncm::fetch_simi(cookie, pool[i].id, 5, simi, &e2)) continue;
        for (const auto& s : simi) take(s, from_simi);
    }

    // 相似歌曲不够就用歌单剩下的补（顺手保证交错时原曲够用）
    for (size_t i = base; i < pool.size() && from_pl.size() < target; ++i) take(pool[i], from_pl);

    if (from_pl.empty() && from_simi.empty()) {
        if (err) *err = "既没读到歌单里的歌，也没拿到相似歌曲";
        return false;
    }

    size_t ip = 0, is = 0;
    while (out.size() < target) {
        bool moved = false;
        if (ip < from_pl.size()) {
            out.push_back(from_pl[ip++]);
            moved = true;
        }
        for (int k = 0; k < 2 && out.size() < target && is < from_simi.size(); ++k) {
            out.push_back(from_simi[is++]);
            moved = true;
        }
        if (!moved) break;
    }
    return !out.empty();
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

                // 种子只是「原生心动模式」的入口。拿不到种子不该直接报错 ——
                // 替代方案（歌单 + 相似歌曲）根本不需要种子。
                std::string seed;
                std::string seed_err;
                bool seed_ok = false;
                const int mode = static_cast<int>(cfg_seed_mode.get());
                if (mode == 1) {
                    seed = cfg_seed_song.get().c_str();
                    seed_ok = !seed.empty();
                    if (!seed_ok) seed_err = "「种子来源」选手填 ID，但没填。";
                } else if (mode == 2) {
                    std::vector<ncm::Song> tmp;
                    std::string e2;
                    if (ncm::fetch_daily(m_cookie, 1, tmp, &e2) && !tmp.empty()) {
                        seed = tmp[0].id;
                        seed_ok = true;
                    } else {
                        seed_err = "取每日推荐首曲失败：" + (e2.empty() ? std::string("返回为空") : e2);
                    }
                } else {
                    if (m_title.get_length() == 0 && m_artist.get_length() == 0) {
                        seed_err = "当前没有正在播放的歌曲。";
                    } else {
                        status.set_item("按当前播放歌曲搜索…");
                        std::string e2;
                        if (ncm::search_song_id(m_cookie, m_title.get_ptr(), m_artist.get_ptr(), seed, &e2)) {
                            seed_ok = true;
                        } else {
                            std::string fb = cfg_seed_song.get().c_str();
                            if (!fb.empty()) {
                                seed = fb;
                                seed_ok = true;
                            } else {
                                seed_err = "按当前歌曲搜不到：" + e2;
                            }
                        }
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
                std::string e_intel;
                bool unsupported = false;
                const bool native_ok =
                    seed_ok && ncm::fetch_intelligence(m_cookie, seed, playlist_id, songs, &e_intel, &unsupported);

                if (!native_ok) {
                    if (!unsupported && seed_ok) {
                        // 歌单类型没问题、种子也有，那是别的原因（网络 / cookie），如实报
                        m_error = "心动模式失败：" + e_intel;
                        return;
                    }

                    // 官方接口只认「我喜欢的音乐」，普通歌单会回 code=400「不支持该歌单类型」。
                    // 这里退回「歌单 + 相似歌曲」的拼法，行为上接近心动模式。
                    const std::string why =
                        unsupported ? "官方心动模式接口只支持「我喜欢的音乐」这个歌单类型" : seed_err;
                    status.set_item("改用相似歌曲拼队列…");
                    status.set_progress(40, 100);
                    std::string e_fb;
                    // 多拼 8 首当余量：VIP / 版权受限的拿不到直链，会被后面过滤掉
                    const int want_n = (cfg_count.get() > 0) ? static_cast<int>(cfg_count.get()) : 30;
                    if (!build_simi_queue(m_cookie, playlist_id, want_n + 8, songs, &e_fb, abort)) {
                        m_error = "心动模式用不了：" + why + "\n\n替代方案也失败了：" +
                                  (e_fb.empty() ? std::string("没拿到任何歌") : e_fb) +
                                  "\n\n（可以在设置里把歌单换成「我喜欢的音乐」，就能走官方接口）";
                        return;
                    }
                    console::printf("foo_netease: 心动模式改用相似歌曲方案（%s）", why.c_str());
                }
            }

            // 官方心动模式接口一次吐整条队列（count 参数不生效，实测 111 首），
            // 替代方案自己就能控制长度。这里先留点余量 —— 拿不到直链的会被丢掉，
            // 真正的裁剪放在筛选之后。
            const size_t want_count =
                (m_mode == mode_intelligence)
                    ? static_cast<size_t>(cfg_count.get() > 0 ? cfg_count.get() : 30)
                    : 0;
            if (m_mode == mode_intelligence && songs.size() > want_count + 8) songs.resize(want_count + 8);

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

            // 过滤掉拿不到直链的之后再裁到「数量」，这样少几首 VIP 也不会凑不满
            if (m_mode == mode_intelligence && m_songs.size() > want_count) m_songs.resize(want_count);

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
            metadb_handle_list handles;
            std::vector<TrackRec> recs;

            // 条目路径用 netease://song/<id>，同时把直链/元信息/封面存进自己的歌曲库。
            // fb2k 之后取信息、取封面、解码全部走我们注册的 input / art 插件，
            // 所以不会出现「播放时元信息被流里的空标签顶掉」和「封面不显示」。
            auto mdb = metadb::get();
            for (const auto& s : m_songs) {
                auto it = m_urls.find(s.id);
                if (it == m_urls.end() || it->second.url.empty()) continue;

                TrackRec r;
                r.id = s.id;
                r.url = it->second.url;
                r.title = s.title;
                r.artist = s.artist;
                r.album = s.album;
                r.cover = s.cover;
                r.duration = s.duration_sec;
                r.bitrate = it->second.bitrate;
                r.codec = it->second.type;
                db_put(r);

                metadb_handle_ptr h = mdb->handle_create(make_track_path(s.id).c_str(), 0);
                if (!h.is_valid()) continue;
                handles.add_item(h);
                recs.push_back(r);
            }
            db_save(&recs);   // 存下来：下次启动、以及直链过期后，元信息和封面都还在

            if (handles.get_count() == 0) {
                popup_message::g_show("生成的播放列表是空的（直链可能已失效）", "网易云音乐");
                return;
            }

            // 把元信息灌进 metadb：播放列表立刻就能显示歌名，
            // 属性页里有标题 / 艺术家 / 专辑 / 时长 / 码率
            apply_metadata(handles, recs);

            // 建列表这一步刻意不用 playlist_manager_v4::create_playlist_ex()。
            // 它有一个 stream_reader* sideInfo 参数（播放列表附加信息，比如自动列表规则），
            // 我们传的是 nullptr；fb2k 2.25 在某些状态下会直接拿这个空指针去读
            // 反序列化数据 —— 空指针虚调用，崩在 foobar2000.exe 里：
            //   failure_00000005.txt  C0000005  @ foobar2000+18F810
            //   mov rax,[rdx]  RDX=0，随后 call [rax+8]
            // 而且它是在我们 setConfigString（db_save）之后 140ms 崩的，
            // 正好是 on_done 里「灌完元信息 → 建列表」那一步。
            // 所以改成老办法：create_playlist（只有名字，没有 sideInfo）再单独插条目，
            // 效果完全一样，路径上没有任何空指针参数。顺便也就不再依赖 v4 接口。
            auto pm = playlist_manager::get();
            t_size target = pfc::infinite_size;

            const bool want_new = cfg_newlist.get() != 0;
            t_size active = want_new ? pfc::infinite_size : pm->get_active_playlist();

            if (active == pfc::infinite_size) {
                pfc::string8 name = "网易云 ";
                name += (m_mode == mode_daily) ? "每日推荐" : "心动模式";
                target = pm->create_playlist(name.get_ptr(), ~0, pfc::infinite_size);
                if (target != pfc::infinite_size) {
                    pm->playlist_insert_items(target, pm->playlist_get_item_count(target), handles,
                                              pfc::bit_array_false());
                } else {
                    // 建不出来（上下文不对）就退回到「追加到当前列表」
                    target = pm->get_active_playlist();
                    if (target != pfc::infinite_size) {
                        pm->playlist_insert_items(target, pm->playlist_get_item_count(target), handles,
                                                  pfc::bit_array_false());
                    }
                }
            } else {
                pm->playlist_insert_items(active, pm->playlist_get_item_count(active), handles,
                                          pfc::bit_array_false());
                target = active;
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
    std::vector<ncm::Song> m_songs;                     // 拿到直链的歌，按播放顺序
    std::map<std::string, ncm::SongUrl> m_urls;         // 歌曲 id -> 直链 + 码率/格式
    size_t m_total = 0;
    size_t m_ok = 0;
};

// ---------------------------------------------------------------- 单曲歌词
// 给「已经在播放列表里的老条目」补歌词用。自动下载只在添加时跑一次，
// 之前加的条目得靠这个补。
class lyric_task : public threaded_process_callback {
public:
    lyric_task(const char* id, metadb_handle_ptr handle) : m_id(id), m_handle(handle) {}

    void run(threaded_process_status& status, abort_callback& abort) override {
        try {
            std::string cookie = ncm::normalize_cookie(cfg_cookie.get().c_str());
            if (cookie.empty()) {
                m_error = "还没填 MUSIC_U。\n\n设置 → 工具 → 网易云音乐。";
                return;
            }
            status.set_item("下载歌词…");
            status.set_progress(30, 100);
            std::string lrc;
            if (!ncm::fetch_lyric(cookie, m_id, lrc, &m_error)) return;
            abort.check();
            m_lrc = lrc;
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
        TrackRec r;
        if (!db_get(m_id, r)) {
            popup_message::g_show("歌曲库里没有这首歌，重新添加一次每日推荐即可。", "网易云音乐");
            return;
        }
        r.lyrics = m_lrc;
        db_put(r);
        db_save();

        // 立刻把带歌词的元信息重新灌进 metadb，属性页马上就能看到
        metadb_handle_list list;
        list.add_item(m_handle);
        std::vector<TrackRec> recs(1, r);
        apply_metadata(list, recs);

        console::printf("foo_netease: 歌词已保存（%u 字节）", static_cast<unsigned>(m_lrc.size()));
    }

private:
    std::string m_id, m_lrc, m_error;
    metadb_handle_ptr m_handle;
};

// ---------------------------------------------------------------- 菜单
static constexpr GUID guid_menu_group = {0xa4f1c8d2, 0x3b60, 0x4e57, {0x8c, 0x19, 0x7e, 0x25, 0xb4, 0x60, 0xda, 0x13}};
static constexpr GUID guid_cmd_daily = {0x5d2e7b41, 0xc804, 0x4a93, {0x9f, 0x36, 0x12, 0x8b, 0x70, 0xe5, 0x4c, 0xa7}};
static constexpr GUID guid_cmd_intel = {0x8b3f0e96, 0x7a25, 0x4d18, {0xb1, 0x48, 0x63, 0xd0, 0x9a, 0x27, 0x5e, 0xc2}};
static constexpr GUID guid_cmd_lyric = {0x3f9a72c5, 0x61d8, 0x4e0b, {0x9c, 0x27, 0x84, 0x5a, 0xd3, 0x16, 0x0f, 0xb9}};

static mainmenu_group_popup_factory g_menu_group(guid_menu_group, mainmenu_groups::file_add,
                                                 mainmenu_commands::sort_priority_dontcare,
                                                 "网易云音乐");

class netease_menu : public mainmenu_commands {
public:
    enum { cmd_daily = 0, cmd_intel, cmd_lyric, cmd_total };

    t_uint32 get_command_count() override { return cmd_total; }

    GUID get_command(t_uint32 index) override {
        switch (index) {
            case cmd_daily: return guid_cmd_daily;
            case cmd_intel: return guid_cmd_intel;
            case cmd_lyric: return guid_cmd_lyric;
            default: uBugCheck();
        }
    }

    void get_name(t_uint32 index, pfc::string_base& out) override {
        switch (index) {
            case cmd_daily: out = "添加每日推荐"; break;
            case cmd_intel: out = "添加心动模式"; break;
            case cmd_lyric: out = "下载当前歌曲歌词"; break;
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
            case cmd_lyric:
                out = "给正在播放的网易云条目补下载歌词，存进它的元信息（LYRICS）";
                return true;
            default:
                return false;
        }
    }

    GUID get_parent() override { return guid_menu_group; }

    void execute(t_uint32 index, service_ptr_t<service_base>) override {
        if (index == cmd_lyric) {
            run_lyric();
            return;
        }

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

private:
    static void run_lyric() {
        metadb_handle_ptr track;
        static_api_ptr_t<playback_control> pc;
        if (!pc->get_now_playing(track)) {
            popup_message::g_show("当前没有在播放的歌曲。", "网易云音乐");
            return;
        }
        std::string id;
        if (!parse_track_path(track->get_path(), id)) {
            popup_message::g_show("当前播放的不是网易云条目。", "网易云音乐");
            return;
        }
        service_ptr_t<lyric_task> task = new service_impl_t<lyric_task>(id.c_str(), track);
        threaded_process::g_run_modeless(task, threaded_process::flag_show_progress | threaded_process::flag_show_item,
                                         core_api::get_main_window(), "正在下载歌词…");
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
