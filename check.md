# LinkManager 上线前自查结果

日期：2026-12-21  
验证环境：Debian 13 / GCC 14.2 / C++17 / `-Werror` 开启

## 总体结果

- 构建：`cmake --build build` 通过（无警告）
- 单元测试：`575/575 checks passed`
- `ctest`：`1/1 Passed`
- 5 项最小自测：**全部通过**
- 自查过程中顺手修复了 7 处细节问题（见文末“本次修正”）

---

## 1. handle_probe_ack 与 update_status

| 检查项 | 结果 | 说明 |
|---|---|---|
| `link_id` 越界保护 | ✅ | 调用方 `recv_packet()` 已检查 `link_id >= links_.size()` 和 `transport != nullptr`；`handle_probe_ack()` 入口也增加了同样的越界保护 |
| `acks_received` 只加一次 | ✅ | `update_status()` 内不修改 `acks_received`；仅在 `handle_probe_ack()` 匹配成功后自增一次 |
| 首包初始化顺序 | ✅ | `update_status()` 通过 `acks_received == 0` 判断首包（在自增之前调用），直接赋值 `rtt_ms = sample_rtt`，并显式置 `jitter_ms = 0.0` |
| EWMA 系数方向 | ✅ | RTT 使用 `EWMA_alpha_rtt`（0.125），Jitter 使用 `EWMA_beta_diff`（0.25）；已修正 `ProbeConfig` 中写反的注释 |
| RTT 精度 | ✅ | 使用 `std::chrono::duration<double, std::milli>(now - sent_at).count()`，保留亚毫秒精度 |
| 字节序一致 | ✅ | `read_uint32()` 为大端转主机序；发 PROBE_ACK 时用 `write_uint32()` 按大端写 `echo_sessionid`，实测回环 ACK 匹配成功 |

## 2. on_timer（发包与超时清理）

| 检查项 | 结果 | 说明 |
|---|---|---|
| timerfd 读取清零 | ✅ | `on_timer()` 先调用 `timer_.consume()` 读取 8 字节到期计数；返回 0 时直接返回 |
| 发送失败不入账 | ✅ | `send_probe_once()` 只有 `send_packet()` 成功后才 `pending.push_back()` 和 `probes_sent++`；`next_probe_seq` 也改为发送成功后才递增 |
| 超时清理顺序 | ✅ | `while (!pending.empty() && now - front().sent_at >= timeout)` 循环弹出；每次弹出后执行 `probes_lost++`、`consecutive_timeouts++`、`loss_window_update(id, true)`；本轮有超时结束时只调用一次 `update_link_state(id)` |
| 时间类型统一 | ✅ | `PendingProbe::sent_at`、`now` 全部使用 `Clock = std::chrono::steady_clock`，未使用 `system_clock` |
| 空槽位跳过 | ✅ | `on_timer()` 和 `run()` 均跳过未注册的链路槽位，避免空跑报错日志 |

## 3. 状态机与配置项

| 检查项 | 结果 | 说明 |
|---|---|---|
| 阈值比较符号对齐 | ✅ | 代码使用 `>= degraded_threshold`（3）和 `>= down_threshold`（5）；已将 `ProbeConfig` 注释统一改为 `>=` |
| 初始状态 | ✅ | `LinkStatus::state` 默认 `LinkState::Down`；对端重启后重建的 `LinkStatus` 也为 `Down`，收到有效 ACK 后才转为 `Active` |
| 去除重复状态更新 | ✅ | `update_link_state()` 仅在 `handle_probe_ack()` 末尾调用一次；`recv_packet()` 直接返回结果，无重复调用 |
| session_id 非零 | ✅ | 构造函数对 `session_id == 0` 调用 `generate_sessionid()`；`getrandom` 失败或结果为 0 时回退为 `1`。实测 `LinkManager(0)` 生成 `0xca4debb2` |

## 4. recv 与 PROBE 回复闭环

| 检查项 | 结果 | 说明 |
|---|---|---|
| 非阻塞读排空 | ✅ | `on_readable()` 改为 `for (;;)`，只有 `EAGAIN/EWOULDBLOCK`（或硬错误）才退出；解码失败 `continue`；零长度数据报也 `continue` 继续读下一包 |
| PROBE_ACK 回填字段 | ✅ | 收到 PROBE 后：包头 `session_id = session_id_`（本端），payload 大端写入对端发来的 `session_id`，包头 `type_seq` 原样复制，`link_id` 使用接收链路，未递增本端 `next_probe_seq` |
| PROBE_ACK 不转发上层 | ✅ | `recv_packet()` 中 `PROBE/PROBE_ACK` 分支直接处理，不进入 `on_packet_` 回调 |

---

## 5 个最小自测结果

| # | 场景 | 结果 | 实测输出 / 结论 |
|---|---|---|---|
| 1 | 无对端空跑 | ✅ | `probes_sent == probes_lost + pending.size()` 全程成立；前 2 次超时保持 `Down`；最终 `lost=6` 仍为 `Down`；`LinkManager(0)` 生成非 0 session |
| 2 | 正常建联 | ✅ | 第 1 个 ACK 后 `state=Active(2)`，`sent=1, acks=1, lost=0, rtt=0.0912ms, jitter=0.0000ms, loss=0.000` |
| 3 | 中途断网再恢复 | ✅ | 第 3 次超时切 `Degraded`，第 5 次超时切 `Down`；恢复收到 ACK 后 `state=Active`、`consecutive_timeouts=0`、`acks` 由 1 增至 4 |
| 4 | 对端重启 | ✅ | 新 session 为 `0x0000bbbb`；旧 pending 清空，`sent=1, acks=1, loss=0.000, pending=0, state=Active` |
| 5 | 重复 / 迟到 ACK | ✅ | 重放同一个 PROBE_ACK 后 `duplicate_acks=1`，`acks_received`、`rtt_ms`、`packet_loss_rate`、`loss_window` 均未被污染 |

---

## 本次修正（自查中发现）

1. `ProbeConfig` 中 RTT/Jitter 的 EWMA 系数注释写反，已更正；超时阈值注释统一为 `>=`。
2. 构造函数补齐 `session_id == 0` 时调用 `generate_sessionid()` 的防 0 逻辑。
3. `update_status()` 首包初始化显式设置 `jitter_ms = 0.0`。
4. `handle_probe_ack()` 入口增加 `link_id >= links_.size()` 防护。
5. `on_timer()` 超时循环内重复调用 `update_link_state()`，改为本轮超时结束后只调用一次。
6. `on_readable()` 去掉 32 包上限，零长度数据报改为 `continue`，保证持续排空到 `EAGAIN`。
7. `send_probe_once()` 发送失败时不入 pending、不增加 `probes_sent`；`next_probe_seq` 改为发送成功后才递增。

## 备注

- 接收端若未配置 peer 地址，其自身定时器到期时 `Transport::send()` 可能返回 `EDESTADDRREQ` 并打印发送失败日志；不影响收包/回 ACK 功能，但正式运行时应按链路角色配置 peer 或只在发送端启动探针。
- 恢复后 `packet_loss_rate` 仍按 20 项滑动窗口统计历史丢包，不会因为收到一个 ACK 立即归零；只有 `consecutive_timeouts` 会立即清零并回到 `Active`。
