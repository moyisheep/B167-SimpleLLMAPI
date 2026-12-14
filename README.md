# SimpleLLMAPI

把多家免费 LLM 端点聚合到一个 **OpenAI 兼容接口** 的本地网关。C++17 + SDL3/Dear ImGui，MIT。

无需云服务、无 Electron、无 Node 运行时：一个几 MB 的原生进程，流式逐块透传，不缓冲。

## 当前状态

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M0 | 工程骨架、构建体系、`/healthz` | 完成 |
| M1 | 下游 HTTP 服务、上游 curl multi、SSE 断点透传、`/v1/models`、`/v1/chat/completions`、`model=auto` | 完成 |
| M2 | 多 provider 打分路由、密钥池、rpm/rpd 配额、429/5xx/401 冷却、首 token 前自动换家 | 完成 |
| M2.5 | 路由状态 SQLite 持久化（配额计数、冷却、密钥停用跨重启） | 完成 |
| M3 | 状态接口 `/api/stats` + SDL3/Dear ImGui 控制台（provider 表、最近请求、延迟曲线） | 完成（Windows 实测通过） |
| M3.5 | 下游 keep-alive 连接复用、`Transfer-Encoding: chunked` 请求体 | 完成 |
| M3.6 | TPM 限流：prompt 预扣 + 上游 `usage` 结算，跨重启保留 | 完成 |
| M3.7 | 下游背压（暂停上游）、客户端断开取消上游、上游卡死检测、批量写 | 完成 |
| M3.8 | 本机入口鉴权：`server.api_token`，Bearer / `x-api-key`，恒定时间比较 | 完成 |
| M3.9 | 配置热重载：文件变了就地换 provider/配额/token，状态不丢 | 完成 |
| M4 | 模型目录自动发现 | 完成 |
| M4 | 开机自启/服务定义：Linux systemd user unit 完成，Windows 计划任务提示 | 部分完成 |
| M4.5 | 上游 HTTP/SOCKS 代理，可按 provider 覆盖或绕过 | 完成 |
| M4.7 | 调用历史落库 + 原版 FreeLLMAPI 数据导入 + 历史聚合接口 | 完成 |
| M4.8 | 打开就能用：核心首次运行自动生成默认配置；界面自动拉起核心、设置持久化、上游详情弹窗 | 完成（Windows 实测） |
| M4.9 | 存储层 v2：维度表 + 按天/小时预聚合 + TTFB 直方图，历史永久保留；丰富统计页/历史下钻/明细弹窗；历史按版本号按需刷新 | 完成（Windows 实测） |
| M4 | 托盘图标、Windows SCM 服务 | 待做（需要 Windows 侧编译验证） |

## 两个可执行文件

| 文件 | 作用 |
|---|---|
| `SimpleLLMAPI.exe` | 核心：HTTP 网关 + CLI，无界面，可单独部署 |
| `SimpleLLMAPI-UI.exe` | SDL3 + Dear ImGui 控制台：左侧导航 + 五个页面（统计 / 服务商 / 模型 / 历史 / 在线测试），中英双语，约 1 秒轮询 `/api/stats`，历史数据按落库版本号 `history_rev` 变化才刷新，只管显示，不参与转发 |

## 快速开始

### 1. 配置

把 `config/simplellmapi.example.toml` 复制到：

- Windows：`%APPDATA%\SimpleLLMAPI\simplellmapi.toml`
- Linux：`~/.config/simplellmapi/simplellmapi.toml`

或者直接放在 exe 同目录，或用 `--config` 指定。

**懒得手写也行**：配置文件不存在时，`serve` 会自动生成一份带中文注释的骨架
（`[server]` + 注释掉的 `[[provider]]` 示例），生成后照常启动；把密钥填进去就能转发。

```toml
[server]
bind = "127.0.0.1"
port = 8787
# 留空就放在配置文件同目录；填 "off" 关闭持久化
state_db = ""
# 下游鉴权 token：留空 = 不校验；配上之后除 /healthz 外都要带 token
api_token = ""

[[provider]]
name     = "groq"
base_url = "https://api.groq.com/openai/v1"
models   = ["llama-3.1-8b-instant"]
api_keys = ["gsk_主key", "gsk_备用key"]   # 密钥池，自动轮换
priority = 1        # 越小越优先（硬规则）
weight   = 1.0      # 同优先级内按权重×配额×成功率×延迟打分
rpm      = 30       # 每分钟上限，0 不限
rpd      = 14000    # 每天上限，0 不限
tpm      = 6000     # 每分钟 token 上限，0 不限
```

`api_keys` 不写时会读环境变量 `SIMPLELLMAPI_GROQ_KEY`；单值 `api_key` 仍然支持，会自动并入密钥池。

### 2. 启动

```bash
SimpleLLMAPI.exe doctor     # 先检查配置
SimpleLLMAPI.exe serve      # 默认就是 serve
```

```
INFO  SimpleLLMAPI 0.4.7 已启动
INFO  API   : http://127.0.0.1:8787/v1
INFO  鉴权  : 已启用（Bearer / x-api-key）      # 未配 api_token 时这行不出现
INFO  上游  : groq -> https://api.groq.com/openai/v1 (1 个模型)
```

### 3. 接入任意 OpenAI 客户端

```python
from openai import OpenAI

client = OpenAI(base_url="http://127.0.0.1:8787/v1", api_key="anything")
# 配了 server.api_token 时，这里的 api_key 就填那个 token

stream = client.chat.completions.create(
    model="llama-3.1-8b-instant",   # 或 "auto"
    messages=[{"role": "user", "content": "你好"}],
    stream=True,
)
for chunk in stream:
    print(chunk.choices[0].delta.content or "", end="")
```

## 接口

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/healthz` | 存活与 provider 数量（唯一免鉴权的路径） |
| GET | `/v1/models` | 所有已配置模型 |
| POST | `/v1/chat/completions` | 支持 `stream: true`，上游 SSE 逐块透传 |
| GET | `/api/stats` | 运行状态：provider 冷却/配额（rpm/rpd/tpm）/延迟、按模型统计、累计 token、最近 40 次尝试、`history_rev`（JSON） |
| GET | `/api/stats?format=tsv` | 同上，扁平 TSV，界面用这个（`text/tab-separated-values`） |
| GET | `/api/history?range=24h\|7d\|30d\|90d\|365d\|all` | 调用历史聚合（兼容 `days=N`，`days=0`/`range=all` 表示全部，不再限制 365 天）：总计 / 按小时（24h）/ 按天 / 按 provider / 按 model / 延迟分布 |
| GET | `/api/history?range=...&format=tsv` | 同上，扁平 TSV，分 `#meta` / `#total` / `#hourly` / `#daily` / `#providers` / `#models` / `#latency` 段 |
| GET | `/api/history/records?limit=100&offset=0&from=&to=&provider=&model=&ok=` | 原始调用记录分页（最新在前，`limit` 上限 500，`ok=1/0` 过滤成功/失败） |
| GET | `/api/history/records?...&format=tsv` | 同上，扁平 TSV（`#meta` + `#records`），供界面明细弹窗用 |
| GET | `/` | 服务信息 |

`model` 支持：

- 具体模型名 —— 命中多个 provider 时按 priority/score 排序，逐个尝试
- `auto` —— 所有已配置模型都进候选池，最新鲜、最便宜的先试

一次请求内的失败处理：

- 401/403 → 该密钥停用 1 小时，换下一家
- 429 → 指数退避（5s 起，封顶 300s），同时作用于 key 和 provider
- 5xx / 连不上 → 退避重试；同一家连续 3 次失败整家冷却 30s
- 其它 4xx（如 400） → 客户端问题，原样透传不重试；`auto` 模式下除外（换家，最多 4 次）
- 已经向下游吐过内容就不再回退，只收尾

## 入口鉴权

默认只绑 `127.0.0.1`，同机进程已经能直接调了。要让别的程序不能顺手用你的额度
（或以后把 `bind` 改到 `0.0.0.0`），配一个 token：

```toml
[server]
api_token = "sk-随便一串足够长的随机字符"
```

也可以不落文件，走环境变量：配置留空时读 `SIMPLELLMAPI_TOKEN`（开机脚本里注入更方便）。
配置里写了就以配置为准。

开启后**只有 `/healthz` 免鉴权**，其余路径（`/v1/*`、`/api/stats`、`/`）都要带：

```bash
curl -H "Authorization: Bearer sk-xxx" http://127.0.0.1:8787/v1/models
curl -H "x-api-key: sk-xxx"              http://127.0.0.1:8787/v1/models
```

两种写法等价，`Bearer ` 前缀大小写不敏感。校验用恒定时间比较，不做长度短路；
失败返回 401 `{"error":{"message":...,"type":"invalid_api_key"}}`。
控制台要显示状态，启动时也带上同一个 token：`SimpleLLMAPI-UI.exe --token sk-xxx`；
没带就只会显示"需要 token"。

## 模型目录自动发现

免费端点的模型清单换得比配置快。开这个开关，进程会定时 `GET {base_url}/models`
（带 provider 的密钥），把上游有、配置里没写的模型并进路由表：

```toml
[server]
discover_models   = true
discover_interval = 600    # 秒，最小 30
```

- 启动后 5 秒先跑一轮，之后按间隔重复；拉取在单独线程里做，不占转发线程
- **只做并集**：配置里手写的模型不会被删（有的上游 /models 漏报别名），
  上游下线的模型也不移除，真路由到它时按上游错误照常处理
- 每家单独拉，某家 401/超时只打一条 WARN，不影响其它 provider，也不影响转发
- 发现到新模型会原子换一次路由表，配额/冷却照 M3.9 的方式接续过去
- 失败重试就是下一轮，不做额外退避——目录拉取是低频操作，失败了也无害

## 配置热重载

改配置**不用重启**：进程每 2 秒比对一次配置文件的时间戳和大小，变了就重新解析并整体换掉
provider 列表、配额、密钥池、`api_token`。Windows/Linux 同一套逻辑，不依赖 inotify。
Linux 下也可以 `kill -HUP <pid>` 立刻触发（比等轮询快一点）。

换配置时会做两件事：

1. **状态接续**。旧路由器把（冷却剩余时间、rpm/rpd/tpm 计数、被停用的密钥、EWMA 延迟）
   序列化出来，按 `provider 名 + 密钥指纹` 迁移到新路由器上；新配置里删掉的 provider 自然丢弃。
   所以调顺序、加模型、换权重都不会让配额"清零重来"。
2. **解析失败就退回**。TOML 写坏了只打一条 `WARN 配置重载失败，保留原配置`，旧配置继续服务，
   不会因为一次手滑断开所有客户端。

热重载的边界（这几项改了要重启，日志会提醒）：

- `bind` / `port`：监听地址是启动时绑的
- `state_db`：状态库句柄不重开
- 已经在飞的请求按旧配置跑完，它的 token 结算落在旧路由器上（那一小段用量不计入新计数）

进程内换的是 `shared_ptr`，正在处理的请求持着旧的配置和路由器，所以重载不会让任何请求悬空。

## 上游代理

免费端点经常在某些网络下直连不通，或者你想把所有上游流量统一收口到一个本地代理：

```toml
[server]
proxy = "http://127.0.0.1:7897"     # 或 socks5h://127.0.0.1:1080
```

- 支持 `http://`、`https://`（代理本身走 TLS）、`socks5://`、`socks5h://`；
  需要认证就写进 URL：`http://user:pass@127.0.0.1:7897`
- `socks5h` 让代理做域名解析，`socks5` 是本地解析——需要"远程 DNS"时用前者
- 按 provider 覆盖：

```toml
[[provider]]
name = "cerebras"
proxy = "socks5h://127.0.0.1:1080"   # 单独走另一个
# 或者
proxy = "off"                         # 这家直连，绕过全局代理（off/none/direct 都可以）
```

- 代理影响**所有出站**：chat 转发、模型目录自动发现
- 代理改了热重载立即生效（候选在每次请求时按当前配置算代理）
- 代理连不上时该次请求按传输错误处理：先按规则换下一家，全都失败就返回 502
  ——不会偷偷退回直连，免得你以为流量走了代理其实裸奔

## TPM 限流

`tpm` 是每分钟 token 上限（按密钥计，多密钥各自独立，汇总到 provider 层展示）。

免费端点通常同时限 req/min 和 tokens/min。只看请求数的话，一次长上下文就能撞限额，
而 tpm 又是最容易被上游直接 429 的那一类。这里的做法是**先占后结算**：

1. 请求进来先估算 prompt token（CJK 约 1 字 1 token，ASCII 约 3.5 字符 1 token），
   再加上输出预留（客户端写的 `max_tokens` / `max_completion_tokens`，没写按 256），
   先把额度占住 —— 不然几十个并发会同时看到"还剩很多"，一起冲过上限。
2. 剩余额度连这次的 prompt 都装不下的 provider 直接跳过。预检只看 prompt，
   不看输出预留，否则 tpm 小的账号会被一刀切成"永远没额度"。
3. 请求结束就结算：上游给了 `usage`（`prompt_tokens`/`completion_tokens`，也认
   `input_tokens`/`output_tokens`）就按真实值多退少补；流式不带 usage 时，按写出的
   SSE 字节折算（每帧约 30~40 字节包装，所以按 0.05 token/字节，比真实值略高）。
4. 4xx/5xx/连不上 —— 这条上游根本没产出内容，额度全额退还。

单次预留封顶 `tpm/4`，避免一个 `max_tokens: 8192` 的请求独吞整分钟额度。
窗口是滚动的 60 秒，计数随路由状态一起落库，重启后接着算。

## 背压与断连

慢客户端不该把整条流堆在内存里，客户端按 Esc 也不该让上游继续白跑。

- 下游待写数据超过 **1MB** 就 `curl_easy_pause(CURLPAUSE_RECV)` 暂停该上游，降到 **512KB** 再恢复。
  压力沿 TCP 窗口一路传导回上游，内存不再随输出长度增长。
- 客户端断开（写失败）立刻 `cancel` 对应上游作业：mock 侧实测计划发 40000 帧，只发出 199 帧就被切断。
- 客户端的取消不记成上游的失败（`status = -1`），不会误触发冷却。
- 上游 **30 秒内一个字节都没进来**（`LOW_SPEED_LIMIT=1` / `LOW_SPEED_TIME=30`）判定卡死，按传输错误换家；
  不设总超时，正常的长输出不受影响。
- 客户端读得慢时，`outbox` 里堆着的小块会**合并成一次写**，少一堆 syscall。

## 状态持久化

路由状态存在 `simplellmapi-state.db`（SQLite，单表单行，WAL 模式）：

- 存什么：每个 key 的 rpm/rpd/tpm 计数、窗口剩余时间、冷却剩余、失败/成功计数、EWMA 延迟、是否停用
- 怎么写：内存里标脏，io 线程上 1 秒一次批量落盘，退出前再补一次；没有变化就不写
- 怎么恢复：库里存的是"剩余时间"而不是绝对时间戳，所以系统时间被 NTP 调整也不会算错
- 密钥只存 FNV-1a 指纹，不存明文
- 库打不开、被占用、写失败都只记一条 WARN，自动降级为纯内存，不影响转发
- 配置换成另一把 key 后，旧记录匹配不上就自然失效，不会串到新 key 上

## 控制台

`SimpleLLMAPI-UI.exe [--port 8787]`，只做展示。界面是 SDL3 + Dear ImGui 的现代面板：
左侧导航 + 右侧内容 + 顶部状态/操作栏 + 底部状态栏，中英双语可随时切换，支持亮/暗主题和
按显示器 DPI 自动缩放（125% / 150% 屏字号与控件同步放大）。

- **顶栏**：连接状态、核心版本 / 端口 / 运行时长；右侧一键复制接口地址、暂停/继续、立即刷新、
  亮/暗主题、语言切换、全屏。
- 〔统计〕页：
  - 顶部时间范围切换：24 小时前 / 7 天 / 30 天 / 90 天 / 全部（24h 按小时桶展示 24 根柱，其余按自然日）
  - 四张 KPI 卡：请求数（含每分钟请求数）、成功率（成功/失败数）、Token 用量（输入/输出拆分）、首字延迟（平均 / P50 / P95），下方一行活跃服务商/模型数与历史版本
  - 请求趋势卡：请求（成功/失败堆叠）与 Token（输入/输出堆叠）两种指标切换，悬浮显示该时段明细
  - 首字延迟分布卡：10 档直方图 + P50/P95 标记线，悬浮查看区间、次数与占比
  - 服务商表现表：占比、请求、成功率、Tokens、平均、P50、P95，悬浮看输入/输出/成功/失败，**点击行**下钻该服务商明细
  - 模型排行：按请求或 Token 排序的横向条形榜，**点击**下钻该模型明细
  - 最近请求：全部 / 仅失败切换，按时间倒序
- 〔服务商〕页：可搜索的实时表格（状态、模型/密钥数、成功失败、延迟、rpm/rpd/tpm 配额）；
  **单击上游名**弹出详情（地址、模型/密钥数、成功失败与延迟、配额、冷却/停用，可复制地址，
  Esc 关闭），**双击上游名**复制 base_url。
- 〔模型〕页：可滚动的可用模型目录（来自 `/v1/models`，**单击模型名复制**）；下方模型实时指标表
  （调用数、错误数、成功率、平均首字延迟）。
- 〔历史〕页：
  - 范围切换 24 小时 / 7 / 30 / 90 / 365 天 / 全部，一键导出 CSV（含逐日/逐小时、服务商、模型明细）与「全部明细」
  - 汇总行：请求 / 成功 / 失败 / 输入输出 Token / 首字平均、P50、P95
  - 按小时（24h）或按天、按服务商、按模型三张表，**点击任意行**下钻对应时段 / 服务商 / 模型的调用明细
- 记录明细弹窗：全部 / 成功 / 失败过滤，分页「加载更多」（每页 100 条），展示时间、状态码、服务商、模型、首字、输入/输出、来源；Esc 关闭
- 〔在线测试〕页：直接打本机网关发流式请求，实时显示首字延迟、分片数、总耗时与生成内容，
  可随时取消、跟随滚动、复制结果。
- 未连接核心时内容区顶部显示提示条（需要 token / 核心未连接），并自动尝试拉起核心。
- 侧栏：核心状态摘要、复制诊断信息、端口 / Token 连接设置（应用并重连）、打开配置目录（Windows）。
- 操作反馈统一用底部居中的浮动提示条（复制地址、复制诊断、导出路径等）。

### 打开就能用

- **界面自动拉核心**：启动后 2 秒还连不上核心，就自动拉起 exe 同目录的 `SimpleLLMAPI.exe`
  （无黑框窗口，标准输出转到 `%APPDATA%\SimpleLLMAPI\core.log`）；界面退出时把自己拉起的核心一并收掉。
  不想自动拉起加 `--no-autostart`。
- **设置持久化**：端口、token、亮/暗主题、语言、窗口逻辑尺寸存在 `%APPDATA%\SimpleLLMAPI\ui.ini`，
  下次启动自动恢复；窗口默认居中并记住上次尺寸。
- **核心零配置**：配置文件不存在时自动生成带注释的默认配置。

取数在独立线程里做（libcurl），界面线程只读加锁快照，不碰网络 IO：

- `/api/stats`：约 1 秒一次（暂停时停止）
- `/v1/models`：每 30 秒一次，重连/手动刷新时立即拉
- `/api/history`：不再定时轮询。仅在重连、手动刷新、切换时间范围，或发现 `history_rev` 变化（且距上次拉取 ≥ 2 秒）时刷新，空闲时对核心几乎零额外查询
- 明细查询由界面发起，轮询线程代跑并按序号丢弃过期响应；「加载更多」增量追加

核心没启动时只显示 "核心未连接"，不阻塞、不重试风暴。

快捷键：`Ctrl+C` 复制地址、`空格` 暂停/继续刷新、`F5` 立即刷新、`Ctrl+W` 全屏、`Ctrl+Q` 退出
（输入框聚焦时不触发复制地址 / 空格 / F5）。

## 命令行

```
SimpleLLMAPI [serve] [--config <path>] [--port <n>] [--log-level trace|debug|info|warn|error]
SimpleLLMAPI doctor
SimpleLLMAPI import --from <freeapi.db> [--to <db>] [--dry-run]
SimpleLLMAPI history [--days <n>] [--to <db>] [--compact]
SimpleLLMAPI --install-service [--config <path>] [--port <n>]
SimpleLLMAPI --uninstall-service
SimpleLLMAPI --version

SimpleLLMAPI-UI [--port <n>] [--token <token>] [--light] [--lang zh|en] [--no-autostart]
```

## 调用历史与数据迁移

每次客户端请求在网关里都会留下**一行**历史（换家重试的中间尝试不单独记，否则"请求数"会虚高）：

| 字段 | 说明 |
|---|---|
| `ts` | Unix 秒（UTC） |
| `provider` / `model` | 最终命中的上游与实际使用的模型 |
| `status` / `ok` | 上游 HTTP 状态；传输层失败为 0 |
| `ttfb_ms` | 首字节延迟，失败为 0 |
| `prompt_tokens` / `completion_tokens` | 有 `usage` 就用上游的，没有就按估算/字节折算 |
| `source` / `src_id` | `live` 表示自己记的；导入的行带来源与源表行 id，用于去重 |

写入是**攒批**的：记录先进内存队列（上限 4096 条，超了丢最老的），1 秒定时器批量落一个事务，
进程退出时再 flush 一次。不配 `state_db` 就完全不记，也不占内存。

### 存储层 v2（永久保留 + 低占用）

历史记录**不再按天数清理**，原始行永久保留；为兼顾体量与查询速度，库内同时维护预聚合：

- **维度表**：`providers_dim` / `models_dim` / `sources_dim`，`history` 主表只存 `pid`/`mid`/`src` 整数 id，
  单行更小、文本不重复；索引 `idx_history_ts(ts)` 与 `(src, src_id)` 唯一部分索引。
- **按天聚合** `history_daily(day, pid, mid)`：请求/成功/输入输出 Token/首字延迟和与样本数 + 10 档 TTFB 直方图。
  主键 `WITHOUT ROWID`，所以按天查全量、按服务商/模型统计以及 P50/P95 都只读这一张小表，长期保留。
- **按小时聚合** `history_hourly(hour_ts, pid, mid)`：字段同按天表，只保留最近 **96 小时**，供 24 小时视图。
- **写入即累加**：每条新记录在同一事务里 `INSERT` 主表并 `UPSERT` 天/小时聚合，读多写少也不卡；
  WAL + `synchronous=NORMAL` + `journal_size_limit=8MB` + `cache_size=4MB` 控制内存与临时文件。
- **自动迁移**：打开旧版 schema（`PRAGMA user_version < 1`，带文本列的历史表）时一次性迁到 v2：
  建维度表、重写主表、回填按天/小时聚合，最后 `VACUUM` 回收旧表空间（大库迁移期间勿中断）。
- **查询**：`days=0`/`range=all` 查全部天；`range=24h` 查小时表；其余查天表；`/api/history/records` 才按需扫描主表分页。
- **版本号**：`history_meta.rev` 每次写入/导入/迁移自增，`/api/stats` 以 `history_rev` 暴露，界面据此决定是否重拉历史。
- **回收空间**：`SimpleLLMAPI history --to <db> --compact` 执行 `wal_checkpoint(TRUNCATE)` + `VACUUM`。

```bash
# 从原版 FreeLLMAPI 的库搬调用记录（源库只读打开，不动原数据）
SimpleLLMAPI import --from ~/freellmapi/server/data/freeapi.db --dry-run   # 先看会导多少
SimpleLLMAPI import --from ~/freellmapi/server/data/freeapi.db

# 看统计（不启服务也能查；--days 0 = 全部，--compact 顺便压缩数据库）
SimpleLLMAPI history --days 30
SimpleLLMAPI history --days 0 --compact
```

导出的 CSV 默认写到 `%APPDATA%\SimpleLLMAPI\history-export.csv`（Linux 为配置目录），含顶部汇总注释行，
24 小时视图输出逐小时 8 列，其余输出逐日 8 列，后附服务商与模型各 10 列（含输入/输出、平均/P50/P95）。

- 目标库默认取配置里的 `server.state_db`，也可 `--to` 指定；没有配置时 `--to` 必填。
- 导入靠 `(source, src_id)` 唯一索引去重，**重复跑不会翻倍**，可以放心定期增量导。
- `requests.status` 是字符串：`success/ok/completed/streamed` 或 3 位 HTTP 码算成功，其余算失败。
- `created_at` 是 `datetime('now')` 的 UTC 文本，按 UTC 解析；按天聚合展示时换成本地时区。
- 原版的 `api_keys` 是 AES-256-GCM 加密的，**不导入**（也没有明文可导），只在配置里重新填。

## 开机自启 / 后台服务

### Linux（systemd user unit）

```bash
SimpleLLMAPI --install-service --config ~/.config/simplellmapi/simplellmapi.toml
```

会写 `~/.config/systemd/user/simplellmapi.service`（`ExecStart` 是当前的绝对可执行路径，
带 `Restart=on-failure`），并打印启用命令：

```bash
systemctl --user daemon-reload
systemctl --user enable --now simplellmapi.service
sudo loginctl enable-linger $USER     # 想让它在登录之前就跑，加这个
journalctl --user -u simplellmapi -f  # 看日志
```

token 之类不该写进 unit 的变量，放 `~/.config/simplellmapi/service.env`（可选文件，
`EnvironmentFile=-` 的形式，不存在会被忽略）：

```
SIMPLELLMAPI_TOKEN=sk-xxx
```

`--uninstall-service` 只删 unit 文件，停服务和取消注册的命令会一并打印出来。

### Windows

服务需要可执行文件实现 SCM 入口（响应 start/stop 控制码），否则 `sc create` 起来会报 1053。
这一块还没做，`--install-service` 在 Windows 上会打印登录自启的计划任务命令：

```
schtasks /create /tn "SimpleLLMAPI" /tr "\"C:\path\SimpleLLMAPI.exe\" serve --config \"...\"" /sc onlogon
```

## 构建

见 [docs/build.md](docs/build.md)。Windows 用 VS2019 + vcpkg，Linux 用 FetchContent。

## 已知限制（M4 部分完成）

- SSE 结束会补 `data: [DONE]` 收尾帧（上游自己发过就不重复发），客户端能正常判断流已结束；
  连接随后关闭，普通 JSON 响应可复用连接
- 客户端要 JSON（`stream=false`）但上游回的是 SSE 时，网关会把分片聚合成 OpenAI 兼容的 JSON 再回；
  聚合后不再有逐块输出
- 持久化覆盖路由状态与调用历史，不存响应正文
- TPM 的 prompt 估算把 JSON 结构也算进去了，短消息偏高（靠事后结算回正）；
  流式没有 usage 时按字节折算，与真实用量有偏差
- 背压按"下游待写字节"判断，单个超大响应不读时会一直暂停到客户端恢复或超时
- 上游统一 HTTP/1.1，主动要求 `Accept-Encoding: identity`，避免中间层压缩导致首字延迟
- 代理只决定"怎么出去"，不缓存、不改写请求；代理挂了就是连接失败（502），不会自动绕过
- 鉴权是"单 token 全放行"，没有多用户、权限分级和撤销列表
- 热重载不换 `bind`/`port`/`state_db`；在飞请求的 token 结算落在旧路由器上
- 自动发现的模型只加不减；某家 `/models` 不可用时不会自动下线它的模型
- Windows 侧还没有 SCM 入口和托盘图标（`--install-service` 只给计划任务命令）

## 许可证

MIT。第三方组件见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
