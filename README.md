# foo_netease —— 网易云每日推荐 / 心动模式 → foobar2000 播放列表

一个 foobar2000 组件（x64），在 **文件 → 添加 → 网易云音乐** 里加两个命令，
配置项放在 **设置 → 工具 → 网易云音乐**。

```
文件 → 添加 → 网易云音乐 → 添加每日推荐
                           添加心动模式
```

> 菜单挂在 `mainmenu_groups::file_add`（即「添加…」子菜单里）。想改成「文件 → 网易云音乐」这种平级子菜单，
> 把 `foo_netease.cpp` 里 `g_menu_group` 的第二个参数换成 `mainmenu_groups::file` 即可。
> fb2k 没有可扩展的「播放列表」菜单，播放列表切换器右键菜单是 SDK 不开放的，所以只能放这两个位置。

---

## 一、先说清楚验证到了哪一步

| 部分 | 状态 |
|---|---|
| eapi 签名（AES-128-ECB + MD5）、JSON 解析、三个接口、取直链、生成 m3u8 | ✅ **已用 MinGW 真编译、真跑通**（签名与 Python 实现逐字节一致） |
| 菜单注册、设置页对话框、写播放列表 | ⚠️ 按 SDK 头文件写的，**本机没有 MSVC 所以没编译过**；已配好 GitHub Actions（`.github/workflows/build.yml`），push 上去由 CI 用真实 MSVC + 官方 SDK 编译验证 |

本机实测输出（真实账号 cookie）：

```
[1] eapi_params 前 64 字符: 94783FFDF9D6705736AF2217555658404C51D37F9D5CF041C195C8BC28E88130...
    长度 288（16 的倍数）
[2] 每日推荐 5 首：
    498210  Solitude - 坂本龍一  [Tony Takitani]  294s  fee=8
    215382  雨过后的风景 - Dizzy Dizzo (蔡诗芸)  [黑色彩虹]  243s  fee=1
[3] 搜到 songId = 498210
[4] 心动模式 111 首
[5] 直链拿到 3/3 条 → test_out.m3u8 → HTTP 206 audio/mpeg
```

所以你拿到 dll 后，**网络和解析这块不用再怀疑**，出问题基本只在 UI 胶水层。

---

## 二、目录结构

```
foo-netease/
├─ .github/workflows/
│  └─ build.yml           GitHub Actions：云端编译 + 打包 + 发 Release
├─ core/
│  ├─ json.h              极简 JSON 解析器（header-only）
│  ├─ netease_core.h      接口声明
│  └─ netease_core.cpp    WinHTTP + BCrypt 实现（不依赖 fb2k）
├─ src/
│  ├─ foo_netease.cpp     组件本体：菜单、设置页、写播放列表
│  ├─ foo_netease.rc      设置页对话框（纯 ASCII，中文在代码里设）
│  └─ resource.h
├─ tests/
│  └─ test_core.cpp       独立测试程序（不需要 foobar2000）
├─ foo_netease.vcxproj    工程文件（只含 x64）
└─ .gitignore
```

---

## 三、编译

### 路线 A：GitHub Actions 云端编译（不用装 VS）

仓库里已带 `.github/workflows/build.yml`，推上去就自动编。

**第一次用需要做的：**

```bash
cd foo-netease
git init
git add .
git commit -m "init"
git branch -M main
git remote add origin https://github.com/<你的账号>/<仓库名>.git
git push -u origin main
```

（这几条命令你自己执行——我不替你提交。）

**跑起来之后：**

| 触发 | 结果 |
|---|---|
| push 到 `main` / `master` | 编译 → 产出 artifact |
| push 形如 `v1.0` 的 tag | 额外创建 Release，附 `.fb2k-component` |
| Actions 页面点 **Run workflow** | 手动触发，可指定 SDK 版本 |
| Pull Request | 只编译，不发布 |

下载方式：Actions → 对应那次运行 → 页面底部 **Artifacts** → `foo_netease-1.0-x64`，里面两个文件：

```
foo_netease.dll                      直接丢进 profile\user-components-x64\foo_netease\
foo_netease_1.0_x64.fb2k-component   拖进 foobar2000 窗口，双击即装
```

**workflow 干的事：**

1. `core-test` 作业：用 MSVC 编译 `core` + `tests`，跑一遍并断言 eapi 签名等于
   `94783FFD…8130`（这个值是纯函数结果，与 Python 参考实现逐字节一致）。
   **这一步能抓住"能编译但 AES/MD5 算错"的问题**，不需要网络也不需要 cookie。
2. `build` 作业：从 `foobar2000.org/downloads/SDK-<版本>.7z` 下 SDK（约 780 KB，
   实测无需 UA/Referer，直链可下）→ 解压 → 把工程拷到 `<sdk>\foobar2000\foo_netease\`
   （vcxproj 用的是 `..\SDK`、`..\shared\shared-x64.lib` 这类相对路径，必须落在这个深度）
   → `msbuild /p:Configuration=Release /p:Platform=x64` → 打包 → 上传 artifact。

SDK 版本写在 workflow 顶部的 `env.SDK_VERSION`（当前 `2026-12-03`），
官方发新版后改这一行，或手动触发时在输入框里覆盖。

> 编译报错时 Actions 日志里有完整的 `cl` 报错。把日志贴给我，我这边有同一版 SDK 头文件可以对照改。

### 路线 B：本地编译（需要 VS2022）

1. **装 VS2022**，勾「使用 C++ 的桌面开发」+ Windows 10/11 SDK。
2. **下 SDK**：<https://www.foobar2000.org/SDK> → 最新的 `SDK-2026-12-03.7z`（我用的就是这个版本的头文件）。
3. 解压后把 **整个 `foo-netease` 目录拷到 SDK 的 `foobar2000\` 下**，与 `foo_sample` 同级：

```
foobar2000\
├─ SDK\
├─ shared\
├─ foo_sample\
└─ foo-netease\        ← 放这里，`..` 和 `../shared/shared-x64.lib` 才对得上
```

4. 打开 `foo_netease.vcxproj`（VS 会提示重定向工具集，选确定），配置选 **Release | x64**，生成。
5. 产物 `foo_netease.dll` 放到：

```
D:\tools\foobar2000\profile\user-components-x64\foo_netease\foo_netease.dll
```

6. 重启 foobar2000。`设置 → 工具` 里应该多出「网易云音乐」。

> 想先验核心逻辑、不装 VS 也行：本机已有 MinGW，直接
> `g++ -std=c++17 -O2 core/netease_core.cpp tests/test_core.cpp -lwinhttp -lbcrypt -o test_core.exe`
> 然后 `set NETEASE_COOKIE=MUSIC_U=xxx` 再跑。

---

## 四、设置项

| 设置 | 说明 |
|---|---|
| **MUSIC_U** | 浏览器登录 music.163.com → F12 → Application → Cookies → 复制 `MUSIC_U` 的值。只填值即可，会自动补 `os=pc` |
| **心动模式歌单 ID** | 网页版进入**任意一个你自己的歌单**，地址栏 `playlist?id=` 后面那串数字。接口要求这个歌单真实存在 |
| **心动模式种子来源** | ① 当前播放歌曲（按歌名+歌手自动搜 songId）② 手填歌曲 ID ③ 每日推荐第一首 |
| **备用种子歌曲 ID** | 选①时搜索失败会退回用它；选②时就是它本身 |
| **每日推荐数量** | 默认 30（接口最多给 30~37 首） |
| **音质** | standard / higher / exhigh / lossless |
| **新建播放列表** | 勾选=每次新建；不勾=**追加到当前选中的播放列表**（你选的这个） |

---

## 五、实现要点（为什么这么写）

**1. 为什么走 eapi 而不是普通 `/api`**

每日推荐、心动模式这几个接口只认 eapi 通道：

```
POST https://interface.music.163.com/eapi/api/v3/discovery/recommend/songs
body: params = AES-128-ECB( "路径-36cd479b6b5-JSON-36cd479b6b5-MD5(nobody+路径+use+JSON+md5forencrypt)" )
```

明文 `/api/v3/...` 会返回空或 301，这也是网上很多脚本失败的原因。密钥固定是 `e82ckenh8dichen8`。

**2. 为什么中间落一个 m3u8**

fb2k 不能凭空播一个 songId，但能播 http 流（网络电台就是这么播的）。所以流程是：

```
拉歌曲列表 → 取直链 → 写 %TEMP%\foo_netease_*.m3u8 → playlist_loader 解析成条目 → 插进播放列表
```

这样播放列表里显示的是「歌手 - 歌名」而不是一长串 URL。

**3. 线程**

网络请求在 `threaded_process` 的 worker 线程跑（带进度框、可中止），
播放列表操作放在 `on_done()`——它回主线程，符合 fb2k 的线程约束。

---

## 六、已知限制（接口本身的，不是 bug）

- **直链有时效**：URL 带时间戳签名，几小时后失效。失效后表现为「歌曲打不开」，重新执行一次命令即可。
- **VIP / 付费专辑**拿不到直链，会被跳过（`url` 为 null）。带会员 cookie 能多拿一些。
- **心动模式每次返回整条队列**（实测 111 首，`count` 参数不生效），所以一次会塞进很多歌。
- **追加模式没有去重**：连点两次会有重复条目。
- **代理**：用的是 WinHTTP（走系统代理），不是 fb2k 自己的代理设置。如果你的代理只配在 fb2k 里，需要额外设系统代理。
- 每日推荐一天一换，同一天重复拉结果一样。

---

## 七、出问题时

1. 先看 `View → Console`，组件会打一行 `foo_netease: 加入 N 首（共 M 首，K 首拿到直链）`。
2. 弹窗里的错误文案已经写清楚了，对照着看：
   - `还没填 MUSIC_U` → 设置没填
   - `接口返回 code=301` → cookie 过期，重新取一次
   - `心动模式没有返回歌曲` → 歌单 ID 不是自己的 / 种子 ID 不对
   - `所有歌曲都拿不到直链` → 全是 VIP，换低音质或换会员号
3. 编译报错直接把错误贴给我，接口签名我这边有 SDK 头文件可以对照改。
