# SimpleLLMAPI

把多家免费 LLM 端点聚合到一个 **OpenAI 兼容接口** 的本地网关。C++17 + wxWidgets，MIT。

无需云服务、无 Electron、无 Node 运行时：一个几 MB 的原生进程，流式逐块透传，不缓冲。

## 当前状态

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M0 | 工程骨架、构建体系、`/healthz` | 完成 |
| M1 | 下游 HTTP 服务、上游 curl multi、SSE 断点透传、`/v1/models`、`/v1/chat/completions`、`model=auto` | 完成 |
| M2 | 多 provider 打分路由、密钥池、配额与冷却 | 待做 |
| M3 | wxWidgets 控制台（当前 `SimpleLLMAPI-UI` 只是一个壳） | 待做 |
| M4 | 目录热更新、托盘/自启、发布打包 | 待做 |

## 两个可执行文件

| 文件 | 作用 |
|---|---|
| `SimpleLLMAPI.exe` | 核心：HTTP 网关 + CLI，无界面，可单独部署 |
| `SimpleLLMAPI-UI.exe` | wxWidgets 界面，通过本地 REST 连接核心（M3 完善） |

## 快速开始

### 1. 配置

把 `config/simplellmapi.example.toml` 复制到：

- Windows：`%APPDATA%\SimpleLLMAPI\simplellmapi.toml`
- Linux：`~/.config/simplellmapi/simplellmapi.toml`

或者直接放在 exe 同目录，或用 `--config` 指定。

```toml
[server]
bind = "127.0.0.1"
port = 8787

[[provider]]
name     = "groq"
base_url = "https://api.groq.com/openai/v1"
api_key  = "gsk_xxx"
models   = ["llama-3.1-8b-instant"]
```

`api_key` 留空时会读环境变量 `SIMPLELLMAPI_GROQ_KEY`，避免把密钥写进文件。

### 2. 启动

```bash
SimpleLLMAPI.exe doctor     # 先检查配置
SimpleLLMAPI.exe serve      # 默认就是 serve
```

```
INFO  SimpleLLMAPI 0.1.0 已启动
INFO  API   : http://127.0.0.1:8787/v1
INFO  上游  : groq -> https://api.groq.com/openai/v1 (1 个模型)
```

### 3. 接入任意 OpenAI 客户端

```python
from openai import OpenAI

client = OpenAI(base_url="http://127.0.0.1:8787/v1", api_key="anything")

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
| GET | `/healthz` | 存活与 provider 数量 |
| GET | `/v1/models` | 所有已配置模型 |
| POST | `/v1/chat/completions` | 支持 `stream: true`，上游 SSE 逐块透传 |
| GET | `/` | 服务信息 |

`model` 支持：

- 具体模型名 —— 必须在某个 provider 的 `models` 里
- `auto` —— 取第一个 provider 的第一个模型（M2 换成真正的打分路由）

## 命令行

```
SimpleLLMAPI [serve] [--config <path>] [--port <n>] [--log-level trace|debug|info|warn|error]
SimpleLLMAPI doctor
SimpleLLMAPI --version
```

## 构建

见 [docs/build.md](docs/build.md)。Windows 用 VS2019 + vcpkg，Linux 用 FetchContent。

## 已知限制（M1）

- 下游请求体不支持 `Transfer-Encoding: chunked`，返回 501（主流 SDK 都用 `Content-Length`）
- 下游连接不复用，响应后关闭（SSE 本来也是长连接）
- 不支持 HTTP 代理配置
- 上游统一 HTTP/1.1，主动要求 `Accept-Encoding: identity`，避免中间层压缩导致首字延迟

## 许可证

MIT。第三方组件见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
