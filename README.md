# foo_netease —— 网易云每日推荐 / 心动模式 → foobar2000 播放列表

一个 foobar2000 组件（x64），把网易云的**每日推荐**和**心动模式**直接拉进播放列表，
带上歌名、歌手、专辑、时长、码率、封面，歌词可以按需给单曲下载。

```
文件 → 添加 → 网易云音乐 → 添加每日推荐
                           添加心动模式
                           下载当前歌曲歌词
```

配置在 **设置 → 工具 → 网易云音乐**。

---

## 一、安装

下载 `foo_netease_<版本>_x64.fb2k-component`，**直接拖进 foobar2000 窗口**，确认安装，重启。

或者手动放：

```
<foobar2000 安装目录>\profile\user-components-x64\foo_netease\foo_netease.dll
```

装好后 `设置 → 工具` 里会多出「网易云音乐」。版本号在 `文件 → 参数选项 → 组件` 里能看到。

---

## 二、使用

### 1. 先填 MUSIC_U

浏览器登录 <https://music.163.com> → F12 → Application（应用）→ Cookies → `music.163.com`
→ 找到 `MUSIC_U`，复制它的**值**（不用带 `MUSIC_U=`，会自动补 `os=pc`）。

粘进 `设置 → 工具 → 网易云音乐 → MUSIC_U`。

> 这个值等于登录凭证，几周到几个月过期。过期后表现为接口报 `code=301`，重新取一次即可。

### 2. 设置项

| 设置 | 说明 |
|---|---|
| **MUSIC_U** | 上面那个 cookie 值。留空则什么都拉不到 |
| **心动模式歌单 ID** | 网页版进入一个你自己的歌单，地址栏 `playlist?id=` 后面那串数字。**填「我喜欢的音乐」的 ID 最稳**，原因见下面「心动模式为什么要分两条路」 |
| **心动模式种子来源** | ① 当前播放歌曲（按歌名+歌手自动搜 ID）② 手填歌曲 ID ③ 每日推荐第一首 |
| **备用种子歌曲 ID** | 选①时搜索失败会退回用它；选②时就是它本身 |
| **每日推荐数量** | 默认 30（接口一般给 30~37 首） |
| **音质** | standard / higher / exhigh / lossless。拿不到无损会自动降级 |
| **新建播放列表** | 勾选 = 每次新建一个；不勾 = **追加到当前选中的播放列表** |

### 3. 三个菜单命令

| 命令 | 作用 |
|---|---|
| **添加每日推荐** | 拉今天的每日推荐，加入播放列表 |
| **添加心动模式** | 生成心动模式队列。歌单是「我喜欢的音乐」时走官方接口；其它歌单走「歌单 + 相似歌曲」的替代方案。两种都按 `每日推荐数量` 截断 |
| **下载当前歌曲歌词** | 给**正在播放**的网易云条目下载歌词，存进它的 `LYRICS` 标签 |

> 追加模式**不去重**，连点两次会有重复条目。

### 4. 歌词

**添加每日推荐 / 心动模式时不会自动下载歌词**（30 首要多花十几秒，收益不大）。
需要哪首就在播放它的时候点 **下载当前歌曲歌词**，歌词会以标准 `LYRICS` 标签存进歌曲库：

- **属性页**里能直接看到全文（带 `[mm:ss.xx]` 时间轴的 LRC）
- **ESLyric / foo_uie_lyrics3** 之类读 `%LYRICS%` 的组件能拿到，并且能按时间轴同步滚动

歌词插件自己点「保存到标签」现在也能落地了：组件实现了一个 `input_info_writer`，
写入会回存到歌曲库里的 `LYRICS` 字段（细节见「已知限制」）。

---

## 三、工作原理

### 1. 分层

```
core/            纯 Win32：WinHTTP + BCrypt，不依赖 fb2k SDK
  json.h         极简 JSON 解析
  netease_core   签名、三个业务接口、取直链、取封面、取歌词
src/
  foo_netease.cpp  薄胶水层：菜单、设置页、歌曲库、input/art 插件
  foo_netease.rc   设置页对话框（纯 ASCII，中文在代码里设）
```

`core` 可以脱离 foobar2000 单独编译测试（`tests/test_core.cpp`），所以「签名算错了」这类问题
能在 CI 里被抓住，不用真的启动播放器。

### 2. 为什么要 eapi

每日推荐、心动模式这几个接口只认 eapi 通道：

```
POST https://interface.music.163.com/eapi/<路径>
body: params = AES-128-ECB( "<路径>-36cd479b6b5-<JSON>-36cd479b6b5-<MD5>" )
      MD5 的输入是 "nobody" + 路径 + "use" + JSON + "md5forencrypt"
```

密钥固定 `e82ckenh8dichen8`，结果转大写十六进制。明文 `/api/...` 会返回空或 301，
这是很多脚本失败的原因。

### 3. 为什么条目路径是 `netease://song/<id>`

这是整个组件最关键的设计。播放列表里每个条目不是网易云的裸 http 直链，而是
`netease://song/1234567`。这样 fb2k 取元信息、取封面、解码都**必须**经过我们注册的服务：

```
fb2k 要元信息 → netease_input::open_for_info_read
                 └→ netease_info_reader（返回我们自己的 file_info）

fb2k 要写标签 → netease_input::open_for_info_write
                 └→ netease_info_writer（回写歌曲库，见「已知限制」）

fb2k 要封面   → netease_art_extractor
                 └→ 查库里的 cover 地址 → ncm::http_get 下载 → 内存缓存

fb2k 要解码   → netease_input::open_for_decoding
                 └→ 查库拿直链 → g_open_for_decoding(http URL, from_redirect=true)
                     └→ 包进 netease_decoder
```

**为什么必须包一层 decoder**：直接把 fb2k 自带 http 输入的 decoder 交出去的话，
它的 `get_info()` 返回的是临时流文件里（通常是空）的标签，`get_dynamic_info_track()`
也会回报流里的空信息 —— fb2k 拿这些把 metadb 覆盖掉，表现就是**一按播放标题/歌手全没了，
属性页也变空**。所以 `netease_decoder` 只转发解码相关的调用（`initialize`/`run`/`seek`/
`can_seek`/`on_idle`），`get_info` 返回我们自己的，动态信息一律返回 false。

早期版本用的是「写临时 m3u8 再让 fb2k 解析」的路线，踩了两个坑：`.m3u8` 扩展名不被识别，
以及 `g_path_to_handles_simple` 在「不是播放列表」时会退化成把文件本身当媒体文件塞进列表。
换成伪协议之后这两个问题都不存在了。

### 4. 歌曲库

每条记录存在 foobar2000 的配置里（一个 `cfg_string`，TSV 格式，10 列）：

```
id  直链  歌名  歌手  专辑  时长  码率  格式  封面URL  歌词
```

- 歌词是多行的，存之前转义（`\` → `\\`，换行 → `\n`，制表 → `\t`），读回来再还原
- 上限 **600 条 / 1.2 MB**，超了淘汰旧记录（本次刚加的不淘汰）。歌词单条能到几 KB，
  所以除了条数还要卡总字节数，否则 foobar2000 的配置文件会被撑大
- 内存里有一份 `std::map<id, TrackRec>` 镜像，首次访问时用 `std::call_once` 从配置加载

### 5. 元信息怎么进 metadb

添加完条目后立刻调 `metadb_hint_list_v3::add_hint_forced(handle, info, stats, fresh = true)`。

**`fresh = true` 是关键**。传 `false` 等于告诉 metadb「这份信息来自外部（比如播放列表文件）」，
它之后还会自己去读一遍文件把我们的覆盖掉；`true` 才是「这就是从文件读到的」，权威。

对外暴露的字段：

| 标签 | 来源 |
|---|---|
| `%title%` | 歌名（不含歌手） |
| `%artist%` | 歌手，多个用 ` / ` 连接 |
| `%album%` | 专辑名 |
| `%netease_id%` | 网易云歌曲 ID，方便自己写脚本 |
| `%length%` / `%bitrate%` / `%codec%` | 时长 / 码率 / 格式 |
| `%LYRICS%` | 歌词（LRC），只有手动下载过的才有 |
| 封面 | 走 `album_art_extractor`，取 `cover_front` |

想要「歌手 - 歌名」的显示，把播放列表列格式改成 `%artist% - %title%` 即可。

### 6. 直链过期怎么办

网易云的直链带时间戳签名，几小时就失效。所以播放时如果第一次打开失败，会自动拿 cookie
现取一条新直链再试一次，成功后写回内存里的歌曲库。隔天再播也能响。

### 7. 线程模型

网络请求全部在 `threaded_process` 的 worker 线程跑（带进度框、可中止），
播放列表操作和 metadb hint 放在 `on_done()` —— 它回主线程，符合 fb2k 的线程约束。

### 8. 心动模式为什么要分两条路

`/api/playmode/intelligence/list` 这个接口在服务端有一道歌单类型白名单，**只放行
`playlist.specialType == 5`（也就是「我喜欢的音乐」）**。其它歌单一律：

```json
{"code":400,"message":"不支持该歌单类型","data":null}
```

这不是签名或参数写错了。实测确认过：

| 歌单 | specialType | 结果 |
|---|---|---|
| 我喜欢的音乐 | 5 | `200 SUCCESS`，111 首 |
| 自己建的普通歌单 | 0 | `400 不支持该歌单类型` |
| 热歌榜 / 新歌榜 / 飙升榜 | 10 | `400 不支持该歌单类型` |
| 同一个歌单，换 `type` 参数（fromSearch/fromAlbum/…） | — | 全部 `400`，`type` 被忽略 |
| 换 weapi 通道重发 | — | 结果完全一样，是服务端规则 |

所以组件里是两条路：

```
歌单 = 我喜欢的音乐 → /api/playmode/intelligence/list（官方算法）
其它歌单            → /api/v6/playlist/detail 取歌单
                      → 随机挑几首当种子
                      → /api/v1/discovery/simiSong 每首扩散 5 首相似
                      → 1 原曲 + 2 相似 交错，按「数量」截断
```

判定依据是响应里的 `code == 400 && message 含「歌单类型」`，命中就静默切替代方案，
Console 会打一行说明。如果连替代方案都失败，弹窗会把两条路的原因都写出来。

---

## 四、编译

组件**不依赖 ATL / WTL**：设置页是手写的纯 Win32 `DialogProc`。
原因是官方 SDK 不带 WTL，而 `helpers/foobar2000-lite+atl.h` 需要 ATL+WTL，
干脆不用它，这样只需要 MSVC + SDK 就能编。

### 路线 A：GitHub Actions（推荐，不用装 VS）

推上去就自动编。仓库已带 `.github/workflows/build.yml`：

| 触发 | 结果 |
|---|---|
| push 到 `main` / `master` | 编译 → 上传 artifact → 更新 `latest` 预发布 |
| push 形如 `v1.5` 的 tag | 额外创建**正式** Release |
| Actions 页面 **Run workflow** | 手动触发，可覆盖 SDK 版本 |
| Pull Request | 只编译，不发布 |

两个作业：

1. **核心自检** —— 用 MSVC 编译 `core` + `tests`，跑一遍并断言 eapi 签名等于
   `94783FFD…8130`。这是纯函数结果，不需要网络也不需要 cookie，
   能抓住「能编译但 AES/MD5 算错」的问题。
2. **编译组件** —— 下 SDK → 解压 → 把工程拷到 `<sdk>\foobar2000\foo_netease\`
   （vcxproj 用 `..\SDK`、`..\shared\shared-x64.lib` 这类相对路径，必须落在这个深度）
   → `msbuild Release|x64` → 打包 `.fb2k-component`。

SDK 版本写在 workflow 顶部 `env.SDK_VERSION`（当前 `2026-12-03`），官方发新版改这一行即可。

### 路线 B：本地编译（需要 VS2022）

1. 装 VS2022，勾「使用 C++ 的桌面开发」+ Windows 10/11 SDK
2. 下 SDK：<https://www.foobar2000.org/SDK> → `SDK-2026-12-03.7z`
3. 解压后把**整个 `foo-netease` 目录**拷到 SDK 的 `foobar2000\` 下，与 `foo_sample` 同级：

```
foobar2000\
├─ SDK\
├─ shared\
├─ foo_sample\
└─ foo-netease\        ← 放这里，`..` 和 `../shared/shared-x64.lib` 才对得上
```

4. 打开 `foo_netease.vcxproj`（提示重定向工具集选确定），配置 **Release | x64**，生成
5. `foo_netease.dll` 丢进 `profile\user-components-x64\foo_netease\`，重启

### 只验核心逻辑

不需要 VS 也行，`core` 是纯 Win32：

```bash
g++ -std=c++17 -O2 core/netease_core.cpp tests/test_core.cpp -lwinhttp -lbcrypt -o test_core.exe
set NETEASE_COOKIE=MUSIC_U=xxx
test_core.exe
```

---

## 五、已知限制

接口本身的限制，不是 bug：

- **直链有时效**：几小时后失效。已实现播放时自动换新直链，但换了 cookie 或账号就换不到
- **VIP / 付费专辑**拿不到直链，会被跳过。带会员 cookie 能多拿一些
- **心动模式的官方接口只认「我喜欢的音乐」**（`playlist.specialType == 5`）。普通歌单、官方榜单都会返回 `code=400 不支持该歌单类型`（2026-12 实测，eapi 和 weapi 两条通道都一样，换 `type` 参数也没用）。所以普通歌单走替代方案，见下一条
- **替代方案的队列是拼出来的**，不是官方算法：歌单随机取几首当种子，每首扩散 5 首相似歌曲（`/api/v1/discovery/simiSong` 一次固定给 5 首，`limit`/`offset` 都不生效），再按「1 首歌单原曲 + 2 首相似」交错。随机性来自时间戳，每次点结果不同
- **追加模式不去重**
- **代理**：走 WinHTTP（系统代理），不是 fb2k 自己的代理设置。代理只配在 fb2k 里的话需要额外设系统代理
- 每日推荐一天一换，同一天重复拉结果一样

设计带来的限制：

- **写标签是「写进歌曲库」，不是写进文件**。条目不是本地文件，`netease://` 也不是
  fb2k 认识的文件系统 scheme，所以这里实现了一个 `input_info_writer`，把 `title` /
  `artist` / `album` / `LYRICS` 落回我们自己的歌曲库（`cfg_track_db`）。效果上：
  属性页改标题能生效、歌词插件「保存到标签」也能存下来，但**重启后仍然是歌曲库里的那份**，
  换机器不迁移配置就没了。只支持这四个字段，改别的字段会被丢掉
- **歌曲库跟着 foobar2000 配置走**。清空配置或换机器不迁移配置，库就没了，
  列表里的 `netease://song/<id>` 条目会显示找不到。重新执行一次命令即可
- **没取的元信息**：`%tracknumber%`（接口有 `no` 字段但没取）、`%date%`（每日推荐接口
  不给发行年份）、`%album artist%`、`%genre%`、replaygain

---

## 六、出问题时

1. 先看 `View → Console`，组件会打一行
   `foo_netease: 加入 N 首（共 M 首，K 首拿到直链）`
2. 弹窗文案基本能直接定位：

| 提示 | 原因 |
|---|---|
| `还没填 MUSIC_U` | 设置没填 |
| `接口返回 code=301` | cookie 过期，重新取 |
| `每日推荐是空的，拿不到种子歌曲` | 账号当天没有推荐，改用手填种子 ID |
| `心动模式没有返回歌曲` | 歌单 ID 不是自己的 / 种子 ID 不对 |
| `心动模式用不了：…官方接口只支持「我喜欢的音乐」` | 歌单是普通歌单，官方接口不收；同时替代方案也失败了（多半是网络或 cookie），看后半句 |
| `读歌单失败` / `歌单是空的` | 歌单 ID 填错，或填了别人的私密歌单 |
| `所有歌曲都拿不到直链` | 全是 VIP，换低音质或换会员号 |
| `这首歌没有歌词（纯音乐或无版权）` | 正常，跳过即可 |
| 播放时提示找不到对象 | 歌曲库被清空 / 条目来自别的机器，重新添加一次 |

3. 编译报错把 `cl` 的报错贴出来，`SDK_VERSION` 对应的头文件在 CI 日志里能对上。
