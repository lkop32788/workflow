# Remote Assistance Management System

基于 [Sogou Workflow](https://github.com/sogou/workflow) 构建的远程协助管理系统原型，实现了六个核心场景。

---

## 目录结构

```
mgmt-system/
├── CMakeLists.txt
├── common/
│   ├── Protocol.h          # 消息类型枚举、Wire 格式常量
│   ├── RAMessage.h         # 自定义 ProtocolMessage 头文件
│   └── RAMessage.cc        # encode / append 实现
├── server/
│   ├── ClientManager.h/.cc # 线程安全的客户端注册表 + 待发命令队列
│   ├── SessionManager.h/.cc# 会话生命周期管理
│   └── main.cc             # TCP 服务端 (9090) + HTTP REST API (8080)
└── client/
    ├── ConsentDialog.h     # 跨平台同意弹窗（Linux/macOS/fallback）
    ├── Connection.h/.cc    # 持久 TCP 连接 + 心跳循环 + 命令分发
    └── main.cc             # 客户端 Agent 入口
```

---

## Wire 协议

每条 TCP 消息格式（全部字段大端序）：

```
[4B payload_len] [2B msg_type] [4B seq_no] [N bytes JSON payload]

payload_len = 2 + 4 + len(JSON)
```

消息类型见 `common/Protocol.h`。

---

## 六大功能场景

### 场景 1 — 客户端注册与在线管理

- 客户端启动 → 发送 `MSG_REGISTER`（含主机名、OS、用户名）
- 服务端存入 `ClientManager`，绑定到 `WFConnection*`
- 连接断开时 `WFConnection` 析构函数触发 deleter，自动标记离线
- 每 5 秒一次 `MSG_HEARTBEAT` 保持活跃状态

```bash
# 查看所有客户端
curl http://localhost:8080/api/clients
```

### 场景 2 — 远程桌面（必须用户同意）

流程：
```
控制台 POST /api/clients/{id}/desktop
  → 服务端创建 PENDING 会话，向客户端命令队列追加 desktop_request
  → 客户端下次心跳取到命令 → 本地弹出同意框
  → 用户同意 → 发送 MSG_CONSENT_RESULT(accept) → 服务端更新会话为 ACTIVE
  → 客户端进入快速心跳模式(200ms)，每拍发送 MSG_SCREEN_FRAME(base64 JPEG)
  → 控制台 GET /api/clients/{id}/screen 轮询最新帧
```

用户可随时按 Ctrl-C 终止，或系统托盘点击"断开"。

```bash
# 请求远程桌面
curl -X POST http://localhost:8080/api/clients/myhost-1234/desktop \
     -H 'Content-Type: application/json' \
     -d '{"operator":"Alice"}'
# {"session_id":"s-1","state":"pending"}

# 轮询最新屏幕帧
curl http://localhost:8080/api/clients/myhost-1234/screen
# {"frame":"<base64 JPEG>"}
```

### 场景 3 — 远程控制（二次同意）

- 前提：该客户端必须已有 **ACTIVE 状态的 desktop 会话**
- 控制台发起 `POST /api/clients/{id}/control` → 客户端再次弹框确认
- 同意后控制台通过 `POST /api/clients/{id}/control/event` 注入输入事件

```bash
# 请求控制权
curl -X POST http://localhost:8080/api/clients/myhost-1234/control \
     -d '{"operator":"Alice"}'

# 注入鼠标移动事件
curl -X POST http://localhost:8080/api/clients/myhost-1234/control/event \
     -d '{"session_id":"s-2","event_type":"mouse_move","x":400,"y":300}'

# 注入键盘按键
curl -X POST http://localhost:8080/api/clients/myhost-1234/control/event \
     -d '{"session_id":"s-2","event_type":"key_press","key":"Return"}'
```

### 场景 4 — 文字聊天

- 无需同意，双向实时消息
- 控制台 → 客户端：`POST /api/clients/{id}/chat`
- 客户端 → 服务端：直接发送 `MSG_CHAT`（客户端终端输入即发送）
- 服务端保存聊天记录，可通过 `GET /api/clients/{id}/chat` 检索

```bash
curl -X POST http://localhost:8080/api/clients/myhost-1234/chat \
     -d '{"operator":"Alice","text":"您好，我需要帮您排查一个问题，可以吗？"}'
```

### 场景 5 — 文件推送（需同意）

- 控制台将文件 base64 编码后 `POST /api/clients/{id}/file`
- 服务端创建 FILE 会话并入队 `file_request` 命令（含文件数据）
- 客户端收到命令后弹框显示文件名和大小，用户同意后保存到 `~/Downloads/`
- 服务端不可主动拉取客户端文件（保护隐私）

```bash
# 推送一个小文件（先 base64 编码）
B64=$(base64 -w 0 ./patch.sh)
curl -X POST http://localhost:8080/api/clients/myhost-1234/file \
     -d "{\"operator\":\"Alice\",\"filename\":\"patch.sh\",\"size\":1024,\"data\":\"$B64\"}"
```

### 场景 6 — 系统通知广播

- `POST /api/broadcast` 向所有在线客户端（或指定列表）推送通知
- 客户端收到后调用系统通知 API（notify-send / osascript）
- 客户端自动发送 `MSG_NOTIFY_ACK`；服务端可通过会话状态统计已读情况

```bash
# 广播给所有人
curl -X POST http://localhost:8080/api/broadcast \
     -d '{"operator":"Admin","message":"系统将于今晚 22:00 维护，请保存工作。"}'

# 定向广播
curl -X POST http://localhost:8080/api/broadcast \
     -d '{"operator":"Admin","message":"请更新安全补丁","client_ids":["host-1","host-2"]}'
```

---

## 构建

```bash
# 1. 先在项目根目录构建 workflow
cd /path/to/workflow
cmake -B _build -DCMAKE_BUILD_TYPE=Release
cmake --build _build -- -j$(nproc)

# 2. 构建 mgmt-system
cd mgmt-system
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -- -j$(nproc)
```

生成的可执行文件：
- `mgmt-system/ra-server`  — 管理服务端
- `mgmt-system/ra-client`  — 客户端 Agent

---

## 快速体验

```bash
# 终端 1：启动服务端
./ra-server 9090 8080

# 终端 2：启动客户端 Agent
./ra-client 127.0.0.1 9090

# 终端 3：通过 HTTP API 操作
curl http://localhost:8080/api/clients          # 查看在线客户端
curl -X POST http://localhost:8080/api/clients/<id>/desktop \
     -d '{"operator":"Alice"}'                  # 请求远程桌面
```

---

## 安全设计原则

| 原则 | 实现 |
|------|------|
| **同意不可绕过** | 弹窗在客户端本地生成，服务端无法自动确认 |
| **会话透明可见** | 会话期间终端 / 系统通知实时提示 |
| **用户随时可中断** | Ctrl-C 立即调用 `stop()`，清理所有会话 |
| **操作日志** | 服务端标准输出记录所有 REGISTER / CONSENT / SESSION_END |
| **控制权分离** | 控制权需在桌面会话已激活后单独申请，需二次同意 |
| **隐私保护** | 不支持服务端主动拉取客户端文件 |

---

## 扩展方向

- **TLS 传输加密**：在 CMakeLists.txt 中启用 `TT_TCP_SSL`，提供证书路径
- **身份认证**：HTTP API 加 Bearer Token / Basic Auth 中间件
- **屏幕截图**：Linux 实现 XGetImage+libjpeg；macOS 实现 CGDisplayCreateImage；Windows 实现 GDI/DXGI
- **真正的鼠标/键盘注入**：Linux 使用 XTest extension；Windows 使用 SendInput
- **文件分块传输**：将大文件切片，分多次心跳传输，支持断点续传
- **Web 控制台**：在 HTTP 服务端添加静态文件服务，提供 Vue/React 前端
