# 代码质量与技术债审查报告（Helium 独立审计 · 2027-01-02）

> 由独立只读审计子代理对仓库全量代码（约 18,300 行）扫描生成，作为后续重构与清理的权威清单。

## 一、P0 — 高收益、低成本、修真实隐患（优先修）
1. **跨线程数据竞争（UB）**：`src/core/engine.cpp` 中 `last_daw_leftmost_pid_` 在 `supervisor_loop` 无锁写、在 `coexistence_status()` 持 `state_mu_` 读；`cb_conn_fd_` 为普通 `int` 跨线程读写 → 统一加锁 / 改 `std::atomic<int>`。
2. **`supervisor_loop` 局部 `static int64_t next_focus_poll_ms`**：跨实例/重启残留 → 改为成员变量并在重连时清零。
3. **`diagnostics_json()` 未转义 `session_name()`**：工程名含引号或反斜杠会破坏 JSON → 复用 `json_escape`。
4. **`set_pan_3d` 的 Y 轴未反转 + 缺 `target_hid/gen`**：与已实测验证的 `set_pan_2d_xy` (`pt_cy = 100 - cy`) 对齐。
5. **`WebWsAdapter` 握手边界与生命周期**：
   - `Sec-WebSocket-Key:` / `Upgrade:` 大小写不敏感匹配并检查 `kend == npos` 防止无符号下溢；
   - `stop()` 时主动关闭已连 WS fd 并安全等待连接线程退出，避免裸 `fd` 复用串流与析构 UAF；
   - 去掉 `goto send_http;`。
6. **去重零碎工具**：抽取共享 `str_utils`（`to_lower_copy`/`trim_copy`），复用 `profiles::json_escape` 消除 3 份重复转义；合并 `on_device_disconnected` 与 `tick_timeouts` 重复代码；`panner.html` 统一改走 `/api/v1/*`。

## 二、P1 — 结构模块化拆分（拆掉早期堆积的单体大文件）
1. **拆分 `src/core/engine.cpp`（~3,720 行）**为 5 个清晰编译单元：`engine_transport.cpp` / `engine_mixer.cpp` / `engine_panner.cpp` / `engine_plugins_io.cpp` / `engine_commands.cpp`，并在 `engine.hpp` 明确锁序契约。
2. **拆分 `src/core/wire.cpp`（~1,350 行）**为 `wire_codec.cpp` / `wire_session_tracks.cpp` / `wire_subblock_meter.cpp`。
3. **拆分 `src/adapters/web_ws_adapter.cpp`（~1,050 行，`handle_client` 单函数 835 行）**为 HTTP 工具 + WS 会话 + `/api/v1/*` 路由表，统一错误码，并用 `profiles::parse_json` 取代 `osc_codec.cpp` 的手写 `json_to_osc`。
4. **收敛 `resolve_pan_axes_live` / `pan_axes_cache_`** 至统一的 Mode-5 `cached_pan_params_`，消除临时绑定打断 TSIL 风险。
5. **用条件变量等待替换关键路径里的盲目 `sleep_for`**（如 `get_pan_params`、`set_automation_mode`）。

## 三、P2 — 前端重构阶段一并处理
1. 独立桌面控制台前端重构时替换 `web-test/panner.html`（1,188 行）与 `devices.html`（542 行），并按「推子组 / Folder 树形嵌套」模型重构多控台协同。
2. 清理 `tests/live/__pycache__/` 与本地历史 `artifacts/phase2_0/`。
