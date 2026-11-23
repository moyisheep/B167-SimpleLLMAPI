# 第三方组件与许可证

本项目采用 MIT 许可证。下列依赖均与 MIT 兼容，分发二进制时需同时保留各自的版权与许可声明。

| 组件 | 用途 | 许可证 | 分发义务 |
|---|---|---|---|
| libcurl | 上游 HTTP 客户端 | curl license（MIT/X 派生） | 保留版权声明；不得用 "curl" 名义背书 |
| Asio (standalone) | 下游 HTTP 服务 | Boost Software License 1.0 | 保留版权声明 |
| toml++ | 配置文件解析 | MIT | 保留版权声明 |
| fmt | 字符串格式化 | MIT | 保留版权声明 |
| SQLite | 路由状态持久化 | Public Domain | 无额外义务（感谢原作者） |
| wxWidgets（可选 UI） | 桌面界面 | wxWindows Library Licence（LGPL + 静态链接例外） | 附带许可全文；仅对 wxWidgets 本身的修改需按原条款公开 |
| OpenSSL（仅 Linux 构建的 libcurl 后端） | TLS | Apache-2.0 | 附带 LICENSE 与 NOTICE |

Windows 构建使用 libcurl 的 Schannel 后端，不依赖 OpenSSL。

完整许可文本随发行包一起提供。
