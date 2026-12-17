# Study Note：select / poll / epoll 是什么

> I/O 多路复用（I/O Multiplexing）：让**一个线程**同时监视多个文件描述符（fd），
> 阻塞等待其中任意一个/多个变为可读、可写或异常，就绪后再去处理对应的 fd。
> 常用于网络服务器、Reactor 事件循环，也用于本项目 `link_manager` 的多链路 UDP 收发。

![select / poll / epoll 对比](./select_poll_epoll.svg)

> 图源文件：[`select_poll_epoll.drawio`](./select_poll_epoll.drawio)（可用 draw.io 打开编辑）。

---

## 1. 为什么需要 I/O 多路复用？

最直接的做法是每个 fd 开一个线程阻塞在 `read()` / `recvfrom()` 上，但线程开销大、上下文切换多，
而且 fd 数量一多就很难管理。另一个极端是非阻塞 + 轮询（busy loop），会白烧 CPU。

I/O 多路复用的思路是：**把"等待哪些 fd 就绪"交给内核**，线程睡在
`select` / `poll` / `epoll_wait` 上；内核在 fd 就绪时唤醒线程，并告诉它哪些 fd 可以操作。
这样单线程就能支撑大量连接/链路。

---

## 2. select

```c
int select(int nfds, fd_set *readfds, fd_set *writefds,
           fd_set *exceptfds, struct timeval *timeout);
```

- 用 `fd_set`（位图）表示关注的可读、可写、异常 fd 集合。
- Linux 下 `fd_set` 大小固定，默认最多 `FD_SETSIZE = 1024` 个 fd（fd 编号不能超过 1023）。
- 每次调用：
  1. 把整个 `fd_set` 从用户态拷贝到内核态；
  2. 内核从 `0` 遍历到 `nfds - 1`，逐个检查 fd 是否就绪，复杂度 **O(nfds)**；
  3. 返回时就绪信息会**改写原 `fd_set`**，只保留就绪的位；
  4. 用户态还要再遍历所有 fd，用 `FD_ISSET()` 判断谁就绪。
- 因为集合会被改写，**每次调用前都必须重新填充 `fd_set`**，并保存一份关注集合用于重建。
- 优点：几乎所有 POSIX 平台都支持，fd 少时实现简单。

---

## 3. poll

```c
struct pollfd {
    int   fd;       // 要监视的 fd，-1 表示忽略
    short events;   // 关注的事件（输入参数，如 POLLIN / POLLOUT）
    short revents;  // 实际发生的事件（输出参数）
};

int poll(struct pollfd *fds, nfds_t nfds, int timeout);
```

- 用 `pollfd` 数组代替位图，**没有 1024 的硬上限**（仍受进程 fd limit 和内存限制）。
- 每次调用仍要：
  1. 拷贝整个 `pollfd` 数组到内核；
  2. 内核线性扫描全部 `nfds` 个元素，复杂度 **O(n)**，返回后用户态也要遍历数组看 `revents`。
- 相比 `select` 的改进：
  - `events` 和 `revents` 分离，内核不破坏关注事件，**无需每次重建数组**；
  - 事件类型更丰富（`POLLIN`、`POLLOUT`、`POLLHUP`、`POLLERR` 等）；
  - 不受 `FD_SETSIZE` 限制。
- 本质瓶颈没变：fd 很多时，每次调用仍是"全量拷贝 + 全量扫描"。

---

## 4. epoll（Linux）

```c
int epoll_create1(int flags);                       // 创建内核 epoll 实例，返回 epoll fd
int epoll_ctl(int epfd, int op, int fd,
              struct epoll_event *event);           // ADD / MOD / DEL 关注 fd
int epoll_wait(int epfd, struct epoll_event *events,
               int maxevents, int timeout);         // 只取回就绪事件
```

核心机制：

1. **创建实例**：`epoll_create1()` 在内核创建 `eventpoll` 对象，里面主要有：
   - **interest list**：红黑树保存所有被关注的 fd + 事件（`epoll_ctl` 增删改）；
   - **ready list**：双向链表保存已经就绪的 fd；
   - 等待队列：当 fd 注册进来时，在对应 socket 的等待队列上挂一个回调。
2. **注册一次**：`epoll_ctl(ADD/MOD/DEL)` 只在添加/修改时操作红黑树，不用每次调用都传全量集合。
3. **就绪通知**：当网卡收到数据、socket 变为可读/可写时，内核回调
   `ep_poll_callback` 把对应 fd 挂到 ready list（避免重复入队）。
4. **等待事件**：`epoll_wait()` 只需检查/取走 ready list 上的就绪事件并拷贝给用户态，
   不需要扫描全部关注的 fd，开销与**实际就绪的 fd 数量**相关，而不是总 fd 数。

### 触发模式：LT vs ET

| 模式 | 含义 | 注意点 |
|---|---|---|
| **LT（Level-Triggered，默认）** | fd 只要仍然就绪，`epoll_wait` 就会持续通知 | 编程简单，本项目 P2.4 采用 LT |
| **ET（Edge-Triggered，`EPOLLET`）** | 只在状态变化时通知一次（例如从不可读变为可读） | 必须把 fd 设为非阻塞，并**循环 read/write 直到返回 `EAGAIN`**，否则可能丢事件 |

> 其他注意点：epoll 本身是 Linux 专属；fork/dup 后 fd 共享同一打开文件描述，
> 需要留意 fd 复用和关闭顺序；`epoll_wait` 的 `maxevents` 决定一次最多取回多少事件。

---

## 5. 对比总结

| 项目 | select | poll | epoll |
|---|---|---|---|
| 关注集合 | `fd_set` 位图 | `pollfd` 数组 | 内核 interest list（红黑树） |
| fd 数量上限 | `FD_SETSIZE`（通常 1024） | 无 1024 硬上限 | 无 1024 硬上限（受内存/fd limit 限制） |
| 每次是否拷贝全量集合 | 是 | 是 | 否，只 `epoll_ctl` 一次注册 |
| 内核查找方式 | 线性遍历全部 fd，O(nfds) | 线性遍历全部 pollfd，O(n) | 就绪回调入 ready list，O(就绪数) |
| 用户态查找就绪 fd | 遍历所有 fd + `FD_ISSET` | 遍历所有 pollfd + `revents` | 直接拿到 `epoll_event` 数组 |
| 是否改写关注集合 | 是，每次需重建 `fd_set` | 否，`events` / `revents` 分离 | 否 |
| 触发模式 | 只有 LT 语义 | 只有 LT 语义 | LT（默认）/ ET（`EPOLLET`） |
| 平台 | 跨平台 POSIX | 跨平台 POSIX | Linux 专属 |
| 典型场景 | fd 少、追求可移植 | fd 中等、事件类型较多、可移植 | 大量 fd、高并发、Reactor |

**一句话记忆：**

- `select`：位图，上限 1024，每次全量拷贝 + 内核扫描 + 用户 `FD_ISSET`。
- `poll`：数组，无 1024 上限，每次仍是全量拷贝 + O(n) 扫描，但不用重建关注集合。
- `epoll`：关注列表放在内核，`epoll_ctl` 注册一次，`epoll_wait` 只返回就绪 fd，
  适合海量连接与事件驱动 Reactor；ET 模式记得 `O_NONBLOCK` + 读到 `EAGAIN`。

---

## 6. 与本项目的联系（P2.4）

在 `SOP_v3.md` 的 `link_manager` 设计中：

- 使用**非阻塞 UDP Socket**（`O_NONBLOCK`）+ **level-triggered epoll** + **timerfd** 构建单线程 Reactor；
- 每条物理链路（`eth0` / `wlan0` / 可选 `usb0`）各自持有 UDP Socket，注册到同一个 epoll 实例；
- timerfd 负责周期性探针/超时，epoll_wait 统一驱动链路收发与状态检查；
- 需要正确处理 `EAGAIN` / `EINTR`，空闲时阻塞等待，不忙等。

这也是 `SocketFd` 注释里提到 "socket / epoll / timerfd" 都可以由同一套 fd RAII 管理的原因。
