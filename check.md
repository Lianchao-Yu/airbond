# LinkManager 进度测试报告

日期：2026-12-21  
代码基线：当前工作区（d966c20 + 未提交 `check.md` / `include/linkmanager/link_manager.hpp`）  
测试方式：临时测试程序直接调用 `recv_packet()` / `on_timer()`（单元）+ 真实 UDP loopback / 子进程（集成）

## 总体结果

- 项目自带单测：`575/575 checks passed`，`ctest` 1/1 Passed
- 单元测试（本次清单）：**4 项失败**，其余通过（见下）
- Linux 联调实测：**5 项全部通过**（另有可选的 `tc netem` 观察）
- 当前主要缺口：入向 PROBE 的 `stale_probes` / `peer_probe_seq` 跟踪未实现；`ProbeConfig` 未校验 EWMA 范围

---

## 1. 单元测试（直接调 `recv_packet()` / `on_timer()`，无真实网络）

### 1.1 基础接口契约

- [x] `session_id = 0` 自动生成非零 ID
- [x] `add_link` 对空指针、`link_id >= MAX_LINKS`、重复 `link_id` 返回 `false`
- [x] `get_link_status` 对越界/未注册槽位返回 `false`，`errno = EINVAL`，且不修改 `out`
- [x] 非法 `ProbeConfig`（`probe_interval_ns = 0`）打印错误并 `std::exit(EXIT_FAILURE)`
- [ ] **FAIL**：`EWMA_alpha_rtt = 0.0` 未被构造函数拒绝（当前只校验 interval/timeout，未校验 EWMA 系数范围；`EWMA_beta_diff` 同理）

### 1.2 探测闭环与账本对账

- [x] 发送 PROBE → 收到 PROBE_ACK 后满足 `probes_sent == acks_received + probes_lost + pending.size()`
- [x] 超时清理后同样满足上述账本等式
- [x] 底层 `send()` 失败时不入 `pending`、不递增 `probes_sent`、不推进 `next_probe_seq`
- [x] 收到入向 PROBE 时回包 `type_seq` 原样回显、`session_id` 为本端、payload 回显对端 session_id、不推进本端 `next_probe_seq`

### 1.3 RTT / Jitter 精度与平滑

- [x] 首包 `rtt_ms = sample_rtt` 且 `< 1 ms` 延迟保留为非 0 小数值；`jitter_ms = 0.0`
- [x] 后续包 RTT 按 `EWMA_alpha_rtt = 0.125` 更新（实测 10 ms → 12.500 ms）
- [x] 后续包 Jitter 按 `EWMA_beta_diff = 0.25` 更新（实测 0 ms → 5.000 ms）

### 1.4 滑动丢包窗口（P2.6）

- [x] `kMaxLossWindow = 20` 预热期分母使用当前样本数，不触发空队列 `pop_front`
- [x] 满 20 条后第 21 条挤出最旧样本（20 条丢包 → `1.0`；补 1 条 ACK → `0.95`）
- [x] 连续 20 条 ACK 后 `packet_loss_rate = 0.0`，全程落在 `[0.0, 1.0]`

### 1.5 异常、重复与迟到报文

- [x] `payload == nullptr` 或 `payload_length` 不符时安全丢弃
- [x] `echo_sessionid != session_id_` 或对端 `session_id == 0` 时丢弃，指标不变
- [x] 未匹配 pending 的 PROBE_ACK 只 `duplicate_acks++`，不污染 `rtt_ms` / `loss_window` / `packet_loss_rate`
- [ ] **FAIL**：旧/重复入向 PROBE 未计入 `stale_probes`（发送 seq=10、10、9 后实测 `stale_probes = 0`，期望 2）

### 1.6 序号回绕

- [ ] **FAIL**：入向 PROBE `UINT32_MAX` → `0` → `UINT32_MAX-1` 的新旧判定未实现（`peer_probe_seq` 始终为 0，`stale_probes = 0`）
- [x] PROBE_ACK 匹配 `type_seq = UINT32_MAX` 正常
- [x] `next_probe_seq` 从 `UINT32_MAX` 发送后回绕到 0

### 1.7 对端重启重置

- [x] `has_peer == true` 时收到新非零 session_id：旧 pending 清空、`probes_sent == 1`、`acks_received == 1`、`consecutive_timeouts == 0`、`loss_window` 清空且 `packet_loss_rate == 0.0`、状态回 `Active`

### 1.8 状态机与 `has_peer` 边界（P2.6）

- [x] 尚未收到有效 PROBE_ACK 时连续超时（2 次、3 次）保持 `Down`，不误跳 `Degraded`
- [x] 只收到对端 PROBE、未收到本端 PROBE_ACK 时 `has_peer == false`
- [x] 建联后按 `>=` 口径验证：2 -> `Active`，3 -> `Degraded`，4 -> `Degraded`，5 -> `Down`
- [x] 收到有效 PROBE_ACK 后 `consecutive_timeouts` 清零；接入丢包率/RTT/抖动与恢复条件后，窗口未满足恢复门限时先从 `Down` 抬到 `Degraded`，待 loss < `recover_loss_rate` 且 RTT/jitter 达标才回到 `Active`

---

## 2. Linux 联调实测（epoll / timerfd / 真实 UDP）

### I1. 无对端空跑与 EPOLLERR

- [x] 只起本端，向本机未监听 UDP 端口持续发包：`run()` 正常，socket/transport 未被关闭或销毁
- [x] 1.2 s 实测：`sent=13 lost=9 pending=4`，账本 `sent == acks + lost + pending` 成立
- 观察：未连接的 UDP `sendto` 到关闭的本机端口未产生可见的 `EPOLLERR` 事件（Linux 对未 connect UDP 默认不报 ICMP Port Unreachable），但 socket 保持有效、探测与超时累计正常

### I2. timerfd 排空与 stop() 退出

- [x] `probe_interval_ns = 100 ms`、`probe_timeout_ns = 300 ms` 空跑 1.25 s：`wall=1300.1ms`，`sent=14`（期望约 14.0），超时累计 `lost=10`
- [x] CPU 时间 `0.79 ms`（CPU ratio `0.001`），无 timerfd 漏读导致的空转
- [x] `stop()` 调用后 `50.0 ms` 内退出（一个 timer tick 内），`run()` 返回 0

### I3. 业务包透传与回调隔离

- [x] 双端 UDP 互通后状态 `Active`，RTT 合理（< 100 ms）
- [x] 发送 CTRL / VIDEO / FEC 各触发一次回调（`ctrl=1 video=1 fec=1 other=0`），payload 字节正确
- [x] PROBE / PROBE_ACK 不进入业务回调

### I4. 断链 → 降级 → 断开 → 恢复（UDP 回环模拟）

- [x] 建立 Active 后暂停对端收包：状态依次 `Active → Degraded`（3 次超时）`→ Down`（5 次超时）
- [x] 恢复对端收包后状态回 `Active`，`consecutive_timeouts = 0`，`acks` 从 1 增至 4
- 注：使用 UDP loopback 模拟对端中断，未执行真实 eth0/wlan0 拔线或 iptables 丢包

### I5. 强杀并重启对端进程

- [x] 用 `fork/exec` 启动对端进程（session `0xAAAA`）建立 Active 后用 `SIGKILL` 强杀
- [x] 启动新对端进程（session `0xBBBB`）同端口重连：`peer_session_id = 0xBBBB`，`probes_sent = 1`，`acks_received = 1`，`loss = 0.0`，`pending = 0`，`state = Active`
- [x] 无幽灵 pending，不卡死

### I6. 弱网基线观察（可选）

- 在 `lo` 上执行 `tc qdisc replace dev lo root netem loss 20% delay 10ms 2ms`，双端运行 2.5 s 后已清理 qdisc
- 实测：`sent=51 acks=32 lost=16 loss=0.450 rtt=19.46ms jitter=1.43ms state=2 (Active)`
- 观察：双向 20% 丢包下 RTT 约 20 ms（符合双向 10 ms 延迟），jitter/loss 有明显变化；该次测试时状态机仅依据 `consecutive_timeouts`，后续已接入丢包率/RTT/jitter 判定与恢复条件（覆盖见 `tests/unit1.cpp` 第 8 节）

---

## 其他发现

1. **实现缺口**：`handle_probe_packet()` 只回复 PROBE_ACK，没有按 `(Session ID, peer_probe_seq)` 跟踪入向 PROBE，因此 `stale_probes` 永远为 0、`peer_probe_seq` 永远为 0；序号回绕判定和旧/重复 PROBE 统计尚未实现。
2. **实现缺口**：构造函数只校验 `probe_interval_ns` / `probe_timeout_ns`，未校验 `EWMA_alpha_rtt` / `EWMA_beta_diff` 是否在 `(0, 1]`。
3. **日志噪声**：接收端未配置 peer 时其自身定时器到期会尝试发 PROBE，打印 `Destination address required`；不影响收包/回 ACK。
4. **状态机增强**：`update_link_state()` 仅使用 `has_peer` 与 `consecutive_timeouts`，高丢包（45%）仍保持 Active；如需弱网降级，应补充丢包率/RTT 判定及恢复迟滞。
5. **测试文件**：本次测试程序位于 `/tmp/opencode/progress_unit.cpp`、`/tmp/opencode/progress_integration.cpp`、`/tmp/opencode/netem_obs.cpp`（临时验证，未加入仓库）。
