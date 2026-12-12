# 构建说明

两种构建路径，二选一即可，产物都是同一个 `SimpleLLMAPI.exe`。

## Windows（主力）：VS2019 + vcpkg

### 前置

| 组件 | 版本 | 说明 |
|---|---|---|
| Visual Studio 2019 | 16.11（MSVC 19.29） | 需勾选「使用 C++ 的桌面开发」+ Windows 10 SDK |
| CMake | ≥ 3.21（建议 3.27） | 独立安装，加入 PATH |
| vcpkg | 最新 | 见下 |

> VS2019 自带 CMake 只有 3.20，`CMakePresets.json` 用的是 version 3，需要 ≥ 3.21。

### 安装 vcpkg

```bat
git clone https://github.com/microsoft/vcpkg
cd vcpkg
bootstrap-vcpkg.bat
setx VCPKG_ROOT "%CD%"
```

重新开一个终端让 `VCPKG_ROOT` 生效。

### 锁定依赖基线（重要）

vcpkg 官方把 VS2019 归为「预期支持」，稳定实测只到 VS2022。上游 port 会漂移，所以必须在项目里固定 commit：

```bat
cd <项目目录>
vcpkg x-update-baseline --add-initial-baseline
```

这条命令会往 `vcpkg.json` 写入 `builtin-baseline`。**把它提交进仓库**，否则某天 `curl` 升级后 v142 编不过，会很难查。

### 构建核心

```bat
cmake --preset vs2019-x64-release
cmake --build --preset vs2019-x64-release
```

产物：`build\vs2019-x64-release\bin\SimpleLLMAPI.exe`

首次构建会编译 `curl` / `asio` / `fmt` / `tomlplusplus` / `sqlite3`，约 5–10 分钟。

### 构建含界面

```bat
cmake --preset vs2019-x64-release-ui
cmake --build --preset vs2019-x64-release-ui
```

额外会编译 SDL3 和 Dear ImGui（vcpkg 的 `sdl3` + `imgui`，带 `sdl3-binding` / `sdl3-renderer-binding`），首次约 10–20 分钟。产物多一个 `SimpleLLMAPI-UI.exe`。

界面用独立线程 + libcurl 轮询 `/api/stats?format=tsv`（700ms 一次），SDL3 负责窗口与渲染，Dear ImGui 负责控件与字体（中文用 `C:/Windows/Fonts/msyh.ttc`）。界面目标按 Windows 子系统编译，入口由 SDL3 的 `SDL_main.h` 提供（`WinMain`），`--port` / `--token` 命令行参数照常可用。

启动顺序无所谓：先开 UI 会显示"核心未连接"，核心起来后 700ms 内自动接上。

### 打包

```bat
cmake --install build\vs2019-x64-release --prefix dist\SimpleLLMAPI-x64
```

`install()` 已配置 `RUNTIME_DEPENDENCY_SET`，会把 `libcurl.dll` 等运行时 DLL 自动收进 `dist\SimpleLLMAPI-x64`，并排除 `C:\Windows` 下的系统组件。

用 UI 预设（`vs2019-x64-release-ui`）配置时，界面版会一起打包：`SimpleLLMAPI-UI.exe` 连同 `SDL3.dll` 一起进发布目录，
核心和界面各自收一套运行时依赖。

排除正则必须写成大小写兼容的形式（如 `[Ss]ystem32`）且兼容两种路径分隔符：CMake 的正则区分大小写，写成小写 `system32` 会匹配不上，`kernel32.dll`、`ws2_32.dll` 这些系统 DLL 会被原样打进发布目录。

MSVC 运行时（`msvcp140.dll` / `vcruntime140*.dll`）由 `InstallRequiredSystemLibraries` 从 VS 的 redist 目录单独补齐，保证目标机没装 VC++ 运行库也能直接跑。

## Linux：FetchContent

```bash
sudo apt install build-essential cmake libcurl4-openssl-dev libsqlite3-dev

cmake --preset linux-release
cmake --build --preset linux-release -j8
```

产物：`build/linux-release/bin/SimpleLLMAPI`

依赖（Asio / toml++ / fmt）由 `FetchContent` 从 GitHub 拉取，都是 header-only，只下载不编译。SQLite 用系统的 `libsqlite3-dev`（CMake 内置 `FindSQLite3`），Windows 上由 vcpkg 的 `sqlite3` port 提供同一个 `SQLite::SQLite3` target。

## 关键编译约定

| 项 | 值 | 原因 |
|---|---|---|
| C++ 标准 | `/std:c++17` | VS2019 的 C++20 只是半成品，`std::format` 还要求 `/std:c++latest` |
| 源码/执行字符集 | `/utf-8` | 界面和日志里的中文不正化会乱码 |
| `__cplusplus` | `/Zc:__cplusplus` | 默认报 `199711L`，会让 simdjson 之类误判 |
| 配置 | 只保留 `Release` | 当前阶段按约定只编 Release；`CMAKE_CONFIGURATION_TYPES` 已收敛 |
| 静态/动态 | `x64-windows`（`/MD` + DLL） | vcpkg 最成熟的组合，避免 `LNK2038` |

## 常见问题

**LNK2038：RuntimeLibrary 不匹配**

说明链路上混了 `/MT` 和 `/MD` 的产物。清掉 `build\` 和 vcpkg 的 `installed\` 后重来；不要手工拼装预编译库。

**中文在控制台显示成方块**

确认是 `/utf-8` 编译，并且 `main()` 里调用了 `SetConsoleOutputCP(CP_UTF8)`（已内置）。Windows Terminal 需要字体支持中文。

**vcpkg 找不到 VS2019 / 报 toolset 不是 v142**

preset 已设 `VCPKG_PLATFORM_TOOLSET=v142`。若仍失败，确认 VS2019 的 C++ 工作负载和 SDK 已装。

**某个 port 在 v142 上编译失败**

多半是 baseline 漂移。回退 `builtin-baseline` 到上一个可用 commit，或对该 port 写 `overrides`。

**构建时报 MSB3073 /「系统找不到指定的路径」**

这是 vcpkg 的 applocal 步骤（把 `libcurl.dll` 等拷到输出目录）挂了。它在 configure 时用 `find_program(pwsh)` 找一次 PowerShell，把绝对路径写进工程文件的后构建步骤；那个路径一旦失效（临时环境、沙箱里的 pwsh），构建就会以 `MSB3073` 失败，错误信息里完全看不出跟 vcpkg 有关。

`CMakeLists.txt` 已在 `project()` 之前把 `Z_VCPKG_POWERSHELL_PATH` 钉到系统自带的 `%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe`，不会再写死易失路径。旧 `build\` 目录重新 configure 一次即可（`CMakeCache.txt` 里的 `Z_VCPKG_PWSH_PATH` / `Z_VCPKG_POWERSHELL_PATH` 会被覆盖）。

**端口被占用**

```
SimpleLLMAPI.exe serve --port 8899
```

**Windows 防火墙弹窗**

默认只绑 `127.0.0.1`，不会触发。要把服务开放到局域网才需要改 `bind` 并加防火墙规则。

## 验证

```bash
./SimpleLLMAPI serve --config ./simplellmapi.toml --log-level debug
curl http://127.0.0.1:8787/healthz
curl http://127.0.0.1:8787/v1/models
curl -N -X POST http://127.0.0.1:8787/v1/chat/completions \
  -H 'Content-Type: application/json' \
  -d '{"model":"auto","messages":[{"role":"user","content":"hi"}],"stream":true}'
```

流式请求应该逐块出现，而不是等整段结束才一次性输出——这是本项目相对原版最核心的差异。

## 路由自测（M2）

不需要真实 provider，用几个本地假上游把失败路径全跑一遍：9900 恒 429、9901 恒 500、9902 恒 400、9903/9904 正常 SSE、9905 恒 401。

```bash
python3 mock_multi.py &            # 六个端口同时监听
./SimpleLLMAPI serve --config multi.toml --log-level debug &
```

对每个模型各打一次，卡住时看日志里的「尝试 n/m」「换下一家」「密钥已停用」：

| 场景 | 期望 |
|---|---|
| 首选 429 | 自动换到下一家，客户端拿到正常 SSE |
| 首选 500 | 同上 |
| 首选 400（指定模型） | 400 原样透传，不换家 |
| `rpm = 1` | 第二次请求落到下一个 provider |
| 首选 401 | 该 key 停用，换家；第二次请求直接跳过它 |
| `auto` | 连续换家直到拿到 2xx，最多 4 次 |

## TPM 自测（M3.6）

假上游在 `model` 名里带 `usage` 时会在流末尾补一帧 `"usage":{"prompt_tokens":30,"completion_tokens":12}`，
用来验证「结算」和「折算」两条路径。

| 场景 | 期望 |
|---|---|
| `tpm = 100`，发一个小 prompt | 200，`/api/stats` 的 `tpm_used` 落在这条 REAL 用量上 |
| `tpm = 100`，prompt 很长（估算 > 剩余额度） | 503，日志 `跳过 p200：配额耗尽（rpm/rpd/tpm）` |
| model 含 `usage` | `tpm_used` 精确变成 42（父 30 + 12），和估算无关 |
| `tpm = 100` 打满后再请求 | 503；60 秒窗口滚过后恢复 |
| `tpm = 5000`，10 个并发 | 全部 200，`tpm_used` 只记实际用量（预留已退回） |
| 双密钥 + `tpm = 100` | `tpm_limit = 200`，两把 key 各自计额 |
| 打满后重启 | 日志「状态库已恢复」，重启后仍然 503 |
| 旧库（`v1` 快照，无 token 列） | 正常恢复，token 记为 0，之后自动写下 `v2` |

`max_tokens` 会让预留变大，但结算会退；单次预留封顶 `tpm/4`。

## 背压 / 卡死 / 断连自测（M3.7）

mock 里 `model` 含 `flood` 会连发 40000 帧（约 18MB），9906 端口是"发一帧后静默 45 秒"。

| 场景 | 期望 |
|---|---|
| 正常小流式 | 5 个 delta，日志里没有"暂停上游" |
| `flood` + 客户端不读 | 日志 `下游积压，暂停上游 p200` |
| `flood` + 读两帧就断开 | 日志 `客户端已断开，取消上游`；mock 侧"上游被中断"，发出的帧数远小于 40000 |
| 客户端取消后 | provider `fail` 不增加、不进入冷却（取消不是上游的错） |
| 请求 `stall` | 约 30 秒后日志 `流式传输中断：Timeout was reached`，已吐过的首帧之后按收尾处理 |

## 入口鉴权自测（M3.8）

配置里加 `api_token = "sk-test-123"`（或留空、用 `SIMPLELLMAPI_TOKEN=sk-test-123` 启动），
启动日志应出现 `鉴权 : 已启用（Bearer / x-api-key）`。

| 场景 | 用 curl 打 | 期望 |
|---|---|---|
| 探活 | `/healthz` 不带 token | 200 |
| 无 token | `/v1/models` | 401 `invalid_api_key` |
| Bearer 正确 | `-H "Authorization: Bearer sk-test-123" /v1/models` | 200 |
| Bearer 错误 | `-H "Authorization: Bearer wrong" /v1/models` | 401 |
| 小写前缀 | `-H "Authorization: bearer sk-test-123" /v1/models` | 200 |
| x-api-key | `-H "x-api-key: sk-test-123" /v1/models` | 200 |
| 状态接口 | `/api/stats` 不带 token / 带 token | 401 / 200 |
| 转发 | `/v1/chat/completions` 不带 / 带 token | 401 / 正常流式 |
| 环境变量 | 配置留空 + `SIMPLELLMAPI_TOKEN=env-secret` | 带 env-secret 才 200，旧 token 401 |
| `doctor` | `SimpleLLMAPI doctor --config <有 token 的配置>` | 打印 `下游鉴权：已启用（Bearer / x-api-key，token N 字符）` |
| 界面 | `SimpleLLMAPI-UI --token sk-test-123` / 不带 | 正常出表 / 显示"需要 token" |

## 热重载自测（M3.9）

起两个 mock（9900 持续 429、9903 正常 SSE），配置里放 `priority`、`rpm = 1` 和 `api_token`。

| 场景 | 操作 | 期望 |
|---|---|---|
| 改模型列表 | 给某 provider 的 `models` 加一项 | 2 秒内日志 `配置已热重载`，`/v1/models` 出现新模型 |
| 改 token | 把 `api_token` 换成 T2 | 旧 token 401、新 token 200，日志 `入口鉴权：已更新` |
| 配额接续 | `rpm = 1` 的 provider 打一次，然后改注释触发重载 | `/api/stats` 的 `rpm_used` 仍为 1，再打一次 503 |
| 冷却接续 | 让某 provider 429 进入冷却，随即重载 | `/api/stats` 的 `cooldown_s` 仍 >0 |
| 写坏配置 | 追加一行 `[server]` 制造重复表 | 日志 `配置重载失败，保留原配置`，服务照常 200 |
| 手动触发 | 改配置后 `kill -HUP <pid>` | 1 秒内生效（不等轮询） |
| 改 bind/port | 改 `port` | 日志提示需要重启，监听不变 |
| 并发中重载 | 流式请求进行中改配置 | 流式正常结束，核心不崩 |

## 模型目录自动发现自测（M4）

mock 需要实现 `GET /v1/models`（返回 `{"object":"list","data":[{"id":"..."}]}`），
再准备一个"密钥错误、GET 返回 401"的 provider。

| 场景 | 期望 |
|---|---|
| `discover_models = true` 启动 | 约 5 秒后日志 `<provider> 自动发现新模型 N 个：...`，`/v1/models` 里出现新 id |
| 上游返回的模型配置里已有 | 不重复追加，也不打"自动发现"日志 |
| 某家 `/models` 401 | 只一条 `模型目录拉取失败 <name>：HTTP 401`，其它 provider 照常发现 |
| 下一轮（间隔到）无新增 | 不再打"自动发现"日志（日志条数不增长） |
| 热重载把 `discover_models` 改 false | 之后不再有拉取日志 |
| 自动发现与转发并发 | 拉取期间 chat 请求正常，`/api/stats` 的配额计数不归零 |

## 服务定义自测（M4）

Linux 上用临时 `HOME`（不污染真实目录）跑一遍：

| 场景 | 期望 |
|---|---|
| `--install-service --config <toml>` | `~/.config/systemd/user/simplellmapi.service` 出现，`ExecStart` 是绝对 exe 路径 + 绝对配置路径 |
| 重复执行 | 打印 `已覆盖`，内容随之更新（带 `--port` 就会写进 ExecStart） |
| `systemd-analyze verify <unit>` | 无输出、退出码 0 |
| `--uninstall-service` | 文件被删掉，并打印 `systemctl --user disable --now` |
| 配置路径不存在 | 仍然能生成 unit（安装不该依赖配置合法） |
| Windows | 不生成文件，打印 `schtasks /create ... /sc onlogon` 命令 |

## 上游代理自测（M4.5）

需要一个小代理：普通 HTTP 正向代理（转发绝对 URI，加 `Connection: close`），
把每条转发的请求写进日志，就能看出流量有没有真的经过代理。

| 场景 | 期望 |
|---|---|
| `proxy = "http://127.0.0.1:9928"` + chat | 200，代理日志出现 `POST .../chat/completions` |
| 同一配置 + 模型目录发现 | 代理日志出现 `GET .../models` |
| 某 provider 写 `proxy = "off"` | 这家请求 200，但代理日志里没有它的记录 |
| 流式经代理 | delta 正常逐块到达，不整段缓冲 |
| 代理指向没人监听的端口 | 该次请求按传输错误换家，全失败返回 502 |
| 热重载改 proxy | 下一次请求立刻按新代理出去（无需重启） |
| `doctor` | 打印 `上游代理：...`，并统计有几家直连 |

## 调用历史 / 数据导入自测（M4.7）

造一个假的原版库（列按 FreeLLMAPI 的 `requests` 建）：

```python
import sqlite3
db = sqlite3.connect("fake_freeapi.db")
db.executescript("""
CREATE TABLE requests (
  id INTEGER PRIMARY KEY AUTOINCREMENT, platform TEXT NOT NULL, model_id TEXT NOT NULL,
  key_id INTEGER, status TEXT NOT NULL, input_tokens INTEGER NOT NULL DEFAULT 0,
  output_tokens INTEGER NOT NULL DEFAULT 0, latency_ms INTEGER NOT NULL DEFAULT 0,
  error TEXT, created_at TEXT NOT NULL DEFAULT (datetime('now')),
  ttfb_ms INTEGER, requested_model TEXT, request_type TEXT);
""")
# 插入若干行，created_at 用 "YYYY-MM-DD HH:MM:SS"（UTC），status 用 success/error/rate_limited
```

| 场景 | 期望 |
|---|---|
| `import --from fake.db --to out.db --dry-run` | 打印读取行数、将写入行数、时间范围，目标库不被创建 |
| 去掉 `--dry-run` | 打印 `写入 N 行，已存在跳过 0 行，无法解析丢弃 0 行` |
| 再跑一次 | `写入 0 行，已存在跳过 N 行`（靠 `(source, src_id)` 去重，不翻倍） |
| `history --days 30 --to out.db` | 总计、按 provider、按 model、按天四张表，成功+失败=请求数 |
| 源库带 `ttfb_ms` | 聚合里的首字延迟非 0；没有该列则显示 0，不报错 |
| `created_at` 是毫秒整数 / ISO8601 | 都能解析，不丢行 |
| 源库里没有 `requests` 表 | 退出码 1，明确提示"不是 FreeLLMAPI 的库" |

live 记录（网关自己记的）：

| 场景 | 期望 |
|---|---|
| 正常 `POST /v1/chat/completions` | 1 秒后 `/api/history?days=1` 的请求数 +1，`source=live` |
| 上游 500（唯一候选） | 记 1 条 `ok=0`，`status=500`，客户端收到的是 500 而不再是笼统 502 |
| 中途换家成功 | 仍只记 1 行（记最终命中的 provider/model） |
| 配 `api_token` 后访问 `/api/history` | 不带 token 401，带 Bearer 200 |
| 请求刚结束就 `kill -TERM` | 退出前 flush，库里仍有这条（1 秒定时器没来得及也不丢） |
| `state_db = "off"` | 不记录、不占内存，`/api/history` 返回 503 |
