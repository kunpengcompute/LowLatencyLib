## 自旋 + futex 模式使用约束

本文档分为两部分：第一部分面向**库的使用者**，描述必须遵守的约定、正确/错误用法以及自查方法；第二部分面向**开发者与维护者**，说明设计原理及约束背后的实现细节，便于理解、调试和优化。

---

### 第一部分：使用者约束（快速参考）

使用者需要了解以下规则，以确保程序正确、高效。违反约束可能导致死锁、崩溃或数据不一致。

---

#### 1. 禁止使用进程共享（`PTHREAD_PROCESS_SHARED`）

- **约束**：必须将条件变量的共享属性设为 `PTHREAD_PROCESS_PRIVATE`（默认值），或直接传 `NULL` 属性。若显式指定 `PTHREAD_PROCESS_SHARED`，`pthread_cond_init` 会返回 `ENOTSUP`，条件变量无法使用。
- **自查方法**：搜索代码中所有 `pthread_condattr_setpshared` 调用，确认参数不为 `PTHREAD_PROCESS_SHARED`。务必检查 `pthread_cond_init` 的返回值。

**正确示例 ✅**
```c
pthread_cond_t cond;
// 方式一：使用默认属性（私有）
pthread_cond_init(&cond, NULL);

// 方式二：显式指定私有
pthread_condattr_t attr;
pthread_condattr_init(&attr);
pthread_condattr_setpshared(&attr, PTHREAD_PROCESS_PRIVATE);
int ret = pthread_cond_init(&cond, &attr);
pthread_condattr_destroy(&attr);
if (ret != 0) {
    abort();
}
```

**错误示例 ❌**
```c
pthread_condattr_t attr;
pthread_condattr_init(&attr);
pthread_condattr_setpshared(&attr, PTHREAD_PROCESS_SHARED); // 将会失败
int ret = pthread_cond_init(&cond, &attr);                  // 返回 ENOTSUP
// 若忽略 ret 并继续使用 cond → 条件变量已被标记为 INVALID，后续操作返回 EINVAL
```

---

#### 2. 必须用 `while` 循环包裹所有等待

- **约束**：每次调用 `pthread_cond_wait` / `pthread_cond_timedwait` 必须放在 `while(!condition)` 循环中，**绝不能**使用 `if`。原因：可能存在虚假唤醒，且本库的 `pthread_cond_signal` 可能唤醒多个等待者。
- **POSIX 通用 + 本库高发**：POSIX 规范允许 `pthread_cond_signal` 唤醒多个线程（spurious wakeup），这是所有 `pthread_cond_*` 实现的通用约束。但在 glibc 等标准实现中，此情况实践中极少发生；而本库由于自旋并发检测和回绕广播机制，**唤醒多线程的概率显著高于 glibc**，必须特别重视。
- **本库 signal 唤醒多线程的场景**：
  - 自旋阶段多个等待线程可能同时观测到 `signal_seq` 变化并同时返回。
  - 低 32 位回绕时，会触发一次 `futex_wake(INT_MAX)` 广播唤醒所有等待者。
- **自查方法**：代码审查时确认所有 wait 调用都位于 `while` 语句内；gdb 中可在 wait 返回后打印谓词值以验证。

**正确示例 ✅**
```c
pthread_mutex_lock(&mutex);
while (!data_ready) {                    // while 循环
    pthread_cond_wait(&cond, &mutex);
}
// 处理数据（此时 data_ready 必为真）
pthread_mutex_unlock(&mutex);
```

**错误示例 ❌**
```c
pthread_mutex_lock(&mutex);
if (!data_ready) {                       // 错误：if 可能导致虚假唤醒后继续执行
    pthread_cond_wait(&cond, &mutex);
}
// 可能 data_ready 仍为假，程序逻辑错误
pthread_mutex_unlock(&mutex);
```

---

#### 3. 信号处理函数中绝对禁止调用条件变量函数

- **约束**：异步信号（如 `SIGINT`）的处理函数内**不能**调用 `pthread_cond_signal`、`pthread_cond_wait` 等任何本库接口，否则可能导致死锁或崩溃。
- **自查方法**：检查所有 `sigaction` / `signal` 注册的处理函数，确保不包含 `pthread_cond_*`。

**正确示例 ✅**（仅设置标志，在普通线程中处理）
```c
volatile sig_atomic_t sig_received = 0;

void sig_handler(int sig) {
    sig_received = 1;   // 只设置异步信号安全标志
}

// 普通线程轮询
while (1) {
    if (sig_received) {
        pthread_mutex_lock(&mutex);
        ready = 1;
        pthread_cond_signal(&cond);   // 安全上下文
        pthread_mutex_unlock(&mutex);
        sig_received = 0;
    }
    // ...
}
```

**错误示例 ❌**
```c
void sig_handler(int sig) {
    pthread_mutex_lock(&mutex);       // 可能死锁
    ready = 1;
    pthread_cond_signal(&cond);       // 内部可能打印日志或操作不可重入结构
    pthread_mutex_unlock(&mutex);
}
```

---

#### 4. 注意线程取消的延迟

- **约束**：线程取消（`pthread_cancel`）不会立即终止自旋等待中的线程。自旋阶段每隔 `LOWLAT_COND_CANCEL_CHECK_INTERVAL`（默认 256）次 CPU pause 才会检查取消请求，因此取消响应存在微小延迟。若编译时未定义 `LOWLAT_COND_CANCEL_THREAD`，则自旋阶段完全不检查取消请求。
- **自查方法**：评估可能的最大自旋时间（与 `spin_limit` 配置相关），确保系统容忍该延迟。一般情况下默认值可接受。

---

#### 5. 白名单模式注意线程隔离

- **约束**：如果设置了环境变量 `LOWLAT_COND_WHITELIST=线程名列表`，则只有名字在列表内的线程使用低延迟实现，其余线程回退到原生 glibc 实现。此时，同一个 `pthread_cond_t` 实例**只能被白名单内线程或只能被白名单外线程访问**，严禁混合访问，否则会因数据结构布局不兼容导致未定义行为（包括崩溃、数据损坏）。
- 若未设置该环境变量或设为空，所有线程统一使用低延迟实现，无此限制。
- 线程的白名单判定在第一次条件变量操作时缓存，之后更改线程名无效。**必须在首次调用前设置好线程名**。
- 此功能仅在编译时启用了 `LOWLAT_COND_THREAD_WHITELIST` 宏时生效（默认启用）。若编译时关闭该宏，所有线程均走低延迟路径，不存在白名单隔离问题。

**正确示例 ✅**（不设置白名单，所有线程使用低延迟实现）
```sh
# 不设置 LOWLAT_COND_WHITELIST，或设置为空
```
```c
pthread_setname_np(pthread_self(), "AnyName"); // 可选
pthread_cond_wait(&cond, &mutex);
```

**正确示例 ✅**（设置白名单，确保访问同一 cond 的线程都在名单内）
```sh
export LOWLAT_COND_WHITELIST="Worker,Handler"
```
```c
// 所有操作该 cond 的线程都命名为 "Worker" 或 "Handler"
pthread_setname_np(pthread_self(), "Worker"); // 必须在首次 cond 操作前调用
pthread_cond_wait(&cond, &mutex);
```

**错误示例 ❌**（混合访问）
```c
// 线程 A：名字 "Worker"（在白名单内）→ 使用低延迟实现，按 lowlat_cond_t 布局解读内存
pthread_cond_wait(&cond, &mutex);

// 线程 B：名字 "Other"（不在白名单内）→ 使用原生 glibc 实现，按 glibc 内部布局解读内存
pthread_cond_signal(&cond);   // 未定义行为！两套实现操作同一块内存，布局不兼容
```

---

#### 6. 高性能场景建议绑定 CPU 核心

- **建议**：自旋等待会完全占用一个 CPU 核心。若自旋线程运行在共享核心上，可能干扰其他任务，造成性能抖动。推荐通过 `pthread_setaffinity_np` 或 `taskset` 将这些线程绑定到专用核心。
- 若未绑核，默认启用的 `LOWLAT_COND_SPIN_SCHED_YIELD` 会每隔 `LOWLAT_COND_SPIN_SCHED_YIELD_INTERVAL`（默认 256）次自旋迭代调用 `sched_yield` 让出 CPU，能缓解问题但会引入额外延迟抖动。严格延迟敏感场景可考虑禁用该宏（重新编译），但此时**必须**绑定核心。

---

#### 7. 建议显式调用 `pthread_cond_init` 初始化

- **建议**：相对于静态初始化 `PTHREAD_COND_INITIALIZER`，显式初始化可在程序启动阶段完成，并将可能出现的错误（如属性不支持）尽早暴露，同时避免关键路径上的懒初始化开销。
- **做法**：总是调用 `pthread_cond_init`，并检查返回值。
- **懒初始化行为**：使用 `PTHREAD_COND_INITIALIZER` 时，首次 wait/signal/broadcast 会触发懒初始化（`lowlat_cond_try_init`），通过 CAS 将 magic 从 `LOWLAT_COND_UNINIT` 转为 `LOWLAT_COND_INITING` 再转为 `LOWLAT_COND_INITED`。此过程存在微小竞争开销，且懒初始化不应用属性（默认 `CLOCK_REALTIME` + `PTHREAD_PROCESS_PRIVATE`）。

**推荐 ✅**
```c
pthread_cond_t cond;
int ret = pthread_cond_init(&cond, NULL);
if (ret != 0) {
    abort();
}
```

**不推荐 ❌**（完全依赖静态初始化）
```c
pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
// 懒初始化将在第一次 wait/signal 时发生，可能在关键路径增加微小延迟
// 且无法指定时钟等属性
```

---

#### 8. 销毁前确保所有线程已退出等待

- **约束**：`pthread_cond_destroy` 的行为取决于编译时是否启用了 `LOWLAT_COND_SAFE_DESTROY`（默认关闭）：
  - **默认模式（`LOWLAT_COND_SAFE_DESTROY` 关闭）**：`destroy` 检查 `waiter_count > 0`，若有线程已进入 futex 等待则返回 `EBUSY` 拒绝销毁。**但注意**：`waiter_count` 仅在线程结束自旋阶段、准备进入 futex 时才递增，处于自旋阶段的线程不会被 `waiter_count` 计入。因此，若线程仍处于自旋阶段，`waiter_count` 为 0，`destroy` 会成功返回 0，但自旋线程仍在访问条件变量内存。由于自旋循环内不检查 `magic` 状态（为保证极致性能），自旋线程可能：
    - 在已释放的内存上持续自旋（use-after-free），导致崩溃或数据损坏；
    - 因 `signal_seq` 永远不变而长时间自旋（默认 2^40 次迭代），甚至卡死；
    - 自旋结束后对已释放内存执行 `waiter_count` 递增等写操作，造成未定义行为。
  - 因此，此模式下**必须**确保所有线程都已**完全退出** `wait`/`timedwait` 函数后再调用 `destroy`，仅保证 `waiter_count == 0` 是不够的。推荐做法：通过协作式退出（设置标志 → broadcast → join 所有线程）确保线程已彻底离开 wait。
  - **`LOWLAT_COND_SAFE_DESTROY` 模式（需显式启用）**：`destroy` 会主动递增 `signal_seq` 并广播唤醒所有等待者，然后等待所有线程退出 `wait` 函数（通过 `active_refs` 计数归零确认），最终返回 0。`active_refs` 在线程进入 `wait` 时（解锁互斥量之前）就递增，因此即使线程仍在自旋阶段也能被追踪，不会出现上述自旋阶段的安全漏洞。
- **错误**：在默认模式下，若线程仍处于自旋阶段就调用 `destroy`，虽然返回 0（成功），但会导致自旋线程访问已释放内存或卡死。在 SAFE_DESTROY 模式下，destroy 返回后若仍有线程尝试进入 wait，将返回 `EINVAL`。

**正确示例 ✅**（默认模式，极致低时延）
```c
// 协作式退出：设置标志 → 广播 → join 所有线程确保完全退出 wait → 销毁
pthread_mutex_lock(&exit_mutex);
quit = 1;
pthread_cond_broadcast(&cond);
pthread_mutex_unlock(&exit_mutex);

for (int i = 0; i < num_threads; i++)
    pthread_join(threads[i], NULL);  // 确保线程已完全退出 wait，而非仅 waiter_count == 0

pthread_cond_destroy(&cond);
```

**正确示例 ✅**（SAFE_DESTROY 模式，安全销毁）
```c
// SAFE_DESTROY 模式：destroy 会主动疏散并等待，但仍建议协作式退出
pthread_mutex_lock(&exit_mutex);
quit = 1;
pthread_cond_broadcast(&cond);
pthread_mutex_unlock(&exit_mutex);

for (int i = 0; i < num_threads; i++)
    pthread_join(threads[i], NULL);

pthread_cond_destroy(&cond);  // 安全：即使有残留线程也会等待
```

**错误示例 ❌**
```c
// 强制取消线程后立即销毁（线程可能仍在 wait 中执行清理）
pthread_cancel(thread);
pthread_join(thread, NULL);     // join 返回后清理可能未完成
pthread_cond_destroy(&cond);    // 默认模式：可能返回 EBUSY；SAFE 模式：可能长时间等待
```

**错误示例 ❌**（默认模式下仅依赖 waiter_count 判断）
```c
// 错误：waiter_count == 0 不代表没有线程在 wait 内部
// 线程可能仍处于自旋阶段，waiter_count 尚未递增
// 此时 destroy 成功返回 0，但自旋线程会访问已释放内存或卡死
if (some_external_waiter_count_check == 0) {
    pthread_cond_destroy(&cond);  // 危险！自旋中的线程不受 waiter_count 保护
}
```

---

#### 9. 禁止与递归互斥量（`PTHREAD_MUTEX_RECURSIVE`）一起使用

- **约束**：与条件变量配合的互斥锁必须是非递归的普通锁。若使用递归锁，在线程取消或正常返回时，锁的递归计数可能被破坏，导致死锁。
- **自查方法**：检查 `pthread_mutexattr_settype` 调用，确保条件变量使用的锁类型不是 `PTHREAD_MUTEX_RECURSIVE`。

**正确示例 ✅**
```c
pthread_mutex_t mutex;
pthread_mutex_init(&mutex, NULL);   // 默认类型，非递归

pthread_mutex_lock(&mutex);
while (!ready) pthread_cond_wait(&cond, &mutex);
pthread_mutex_unlock(&mutex);
```

**错误示例 ❌**
```c
pthread_mutex_t mutex;
pthread_mutexattr_t attr;
pthread_mutexattr_init(&attr);
pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE); // 递归锁
pthread_mutex_init(&mutex, &attr);

pthread_mutex_lock(&mutex);
pthread_mutex_lock(&mutex);   // 同一线程多次加锁
while (!ready) pthread_cond_wait(&cond, &mutex); // wait 仅释放一层，取消时可能计数混乱
pthread_mutex_unlock(&mutex);
```

---

#### 10. `LOWLAT_COND_SAFE_DESTROY` 编译期开关

- **约束**：本库提供编译期宏 `LOWLAT_COND_SAFE_DESTROY` 控制销毁行为的安全等级，默认关闭。关闭时保证极致低时延，但需自行保证销毁时无等待者；启用时实现安全销毁，但会有性能损耗。
- **关闭时（默认）**：
  - `pthread_cond_destroy` 检查 `waiter_count > 0`，若有等待者返回 `EBUSY`。
  - `wait`/`timedwait` 不检查 `DESTROYING` 状态，不维护 `active_refs`。
  - **性能优势**：热路径无额外原子操作和分支检查，保证极致低时延。
  - **使用要求**：必须确保所有线程在 destroy 前已**完全退出** `wait`/`timedwait` 函数（参见约束 8）。仅保证 `waiter_count == 0` 不够，因为处于自旋阶段的线程不会被 `waiter_count` 计入，此时 destroy 成功但自旋线程可能访问已释放内存或卡死。
- **启用时**：
  - `pthread_cond_destroy` 会主动唤醒所有等待者并等待它们退出 `wait` 函数后才返回，返回 0。
  - `wait`/`timedwait` 入口和出口会检查 `magic == DESTROYING`，若条件变量正在被销毁则返回 `EINVAL`。
  - 内部维护 `active_refs` 原子计数，追踪所有在 `wait` 函数内部的线程，确保 destroy 不会在线程仍在访问条件变量时释放内存。
  - **性能影响**：`wait`/`timedwait` 热路径增加一次 `active_refs` 原子递增和递减操作，以及出口处的 `magic` 检查，会带来微小开销。
- **自查方法**：确认编译选项与使用场景匹配。若关闭 `LOWLAT_COND_SAFE_DESTROY`（默认），必须确保所有线程在 destroy 前已退出 wait（参见约束 8）。

**推荐 ✅**（默认关闭，极致低时延）
```c
// 编译时无需特殊设置，LOWLAT_COND_SAFE_DESTROY 默认关闭
// 必须确保 destroy 时无等待者，否则返回 EBUSY
pthread_cond_destroy(&cond);
```

**安全销毁场景 🔒**（启用安全销毁，需显式开启）
```sh
# 编译时启用 SAFE_DESTROY
gcc -DLOWLAT_COND_SAFE_DESTROY ...
```
```c
// destroy 会安全等待所有线程退出
pthread_cond_destroy(&cond);  // 即使有残留线程也会安全疏散
```

---

### 第二部分：开发者设计原理

以下从开发者角度阐述上述约束背后的实现原因，以及如何通过这些设计防止信号丢失、保证正确性。

#### 核心同步机制概要

- **64 位 `signal_seq`**：整体作为 64 位原子变量使用，每次 signal/broadcast 递增 1。等待者通过 64 位整体比较判断是否收到信号。
- **futex 等待基于低 32 位**：等待线程会 `futex_wait` 在 `signal_seq` 的低 32 位上，期望值为进入等待那一刻的低 32 位值。futex 仅在入队时做值匹配，一旦入队成功，后续任何对同一地址的 `futex_wake` 都能唤醒它。
- **双检 + 持有计数**：自旋结束后，线程先增加 `waiter_count`，然后**再次检查** 64 位序列号，避免在增加计数与进入 futex 之间信号丢失。
- **活跃引用计数 `active_refs`（仅 `LOWLAT_COND_SAFE_DESTROY` 模式）**：追踪所有正在 `pthread_cond_wait`/`pthread_cond_timedwait` 函数内部执行的线程。线程进入 wait 时递增，退出时递减（包括取消清理路径）。`pthread_cond_destroy` 在 SAFE_DESTROY 模式下等待 `active_refs` 归零后才释放内存，防止 use-after-free。
- **回绕时的防御性广播**：低 32 位溢出回绕时，通过一次额外的 `futex_wake(INT_MAX)` 广播唤醒所有等待者。这不是为了防止 ABA 死锁（futex_wake 不按值过滤，回绕本身不会导致等待者无法被唤醒），而是作为防御性措施确保回绕瞬间所有等待者都被及时唤醒。
- **内存序**：发送方使用 `memory_order_release`，接收方使用 `memory_order_acquire`，确保序列变更及其保护的资源修改对等待线程可见。

#### 各约束的设计根源

1. **不支持进程共享**
   内部 futex 操作通过 `FUTEX_PRIVATE_FLAG` 优化，不适用于跨进程共享。实现中通过检查属性并在 `pthread_cond_init` 中返回 `ENOTSUP` 来阻止误用，同时将条件变量标记为 `LOWLAT_COND_INVALID`，后续操作将返回 `EINVAL`。如果强制使用，由于 futex 没有跨进程管理，其他进程无法正确唤醒，会导致死锁。

2. **必须 while 循环**
   内部并未提供虚假唤醒的完全消除。除了 POSIX 允许的假唤醒外，本库在以下额外情况可能唤醒多个等待者：
   - 自旋阶段多个线程可能同时观测到序列变化，同时返回。这是设计权衡的结果：自旋阶段不做互斥以避免锁开销。
   - 低 32 位回绕时的防御性广播会唤醒所有等待者。这是以安全性为优先的设计。
   - futex 本身可能产生虚假唤醒（spurious wakeup），代码中已处理但等待者仍会被短暂唤醒后重新等待。
   以上均符合 POSIX 对 `pthread_cond_signal` 的语义要求（允许唤醒多个线程），但应用必须用循环重检条件，不能依赖返回值暗示的"信号到达"。

3. **信号处理函数禁用**
   futex 系统调用虽然可重入，但库内部可能使用 `pthread_cleanup_push`、调试日志（`fprintf`）、内存分配等不可重入设施。而且条件变量状态可能在中断时处于不一致（如正在修改 `waiter_count`），信号处理函数中操作条件变量极易导致死锁或数据结构破坏。

4. **取消延迟**
   自旋循环中仅仅每 `LOWLAT_COND_CANCEL_CHECK_INTERVAL`（默认 256）次迭代调用一次 `pthread_testcancel()`，以减少昂贵的取消点检查开销。这导致取消请求可能暂不被响应。若编译时未定义 `LOWLAT_COND_CANCEL_THREAD`，则自旋阶段完全不检查取消请求。开发者可通过调整宏来权衡延迟和性能。

5. **白名单隔离**
   白名单通过 `dlsym(RTLD_NEXT, ...)` 获取原生 glibc 的 `pthread_cond_*` 函数指针。当线程不在白名单时，直接调用原生函数，其内部数据结构与本库的 `lowlat_cond_t` 不兼容。两者操作同一块 `pthread_cond_t` 内存但按不同布局解读，混合访问会导致魔术字错误、计数错乱，进而崩溃或数据损坏。缓存机制（`__thread cached_result`）避免了每次调用重新查找线程名，但要求线程名在首次调用前固定。

6. **CPU 亲和性建议**
   自旋是忙等待，会占据 CPU 时间。在共享核心上，如果自旋时间较长，会影响同核心其他线程的公平性。`LOWLAT_COND_SPIN_SCHED_YIELD` 周期性让出自旋，可以缓和问题，但引发额外上下文切换。设计上提供两种选择，且推荐在性能调优时结合绑核使用。

7. **显式 init 建议**
   懒初始化依靠 CAS 将 magic 从 `LOWLAT_COND_UNINIT` 转为 `LOWLAT_COND_INITING` 再转为 `LOWLAT_COND_INITED`，存在微小竞争开销。懒初始化不应用任何属性（默认 `CLOCK_REALTIME` + `PTHREAD_PROCESS_PRIVATE`），若需自定义属性必须显式调用 `pthread_cond_init`。显式 init 可把初始化成本移出热路径，且能尽早暴露属性错误。

8. **销毁前确保无等待者**
   销毁行为由 `LOWLAT_COND_SAFE_DESTROY` 编译期宏控制（默认关闭）：
   - **默认模式（SAFE_DESTROY 关闭）**：`destroy` 通过 CAS 将 `magic` 设为 `LOWLAT_COND_DESTROYING` 后检查 `waiter_count`，若仍有等待者则恢复 `magic` 为 `LOWLAT_COND_INITED` 并返回 `EBUSY`，强制用户负责同步。此模式无额外性能开销，保证极致低时延。**但存在自旋阶段盲区**：`waiter_count` 仅在线程结束自旋、准备进入 futex 时才递增，处于自旋阶段的线程不被计入。若 `destroy` 在线程自旋期间被调用，`waiter_count == 0`，`destroy` 成功返回 0，但自旋线程仍在访问条件变量内存。由于自旋循环内不检查 `magic`（为保证性能已移除），自旋线程无法感知销毁，可能访问已释放内存或长时间自旋卡死。因此，此模式下必须通过协作式退出（join 所有线程）确保线程已完全离开 `wait` 函数，仅依赖 `waiter_count == 0` 是不安全的。
   - **SAFE_DESTROY 模式（需显式启用）**：`destroy` 通过 CAS 将 `magic` 设为 `LOWLAT_COND_DESTROYING`，然后主动递增 `signal_seq` 并调用 `futex_wake(INT_MAX)` 广播唤醒所有等待者，最后循环等待 `active_refs` 归零（使用 `sched_yield` 避免忙等）。归零后将 `magic` 设为 `LOWLAT_COND_UNINIT` 并返回 0。`active_refs` 在线程进入 `wait` 时（解锁互斥量之前）就递增，覆盖了自旋阶段，因此不存在上述盲区。`wait`/`timedwait` 在入口和出口检查 `magic == DESTROYING`，若发现正在销毁则返回 `EINVAL`，避免访问已释放内存。

9. **递归互斥量禁止**
   `pthread_cond_wait` 实现中，在返回或取消清理时都会调用 `pthread_mutex_lock` 重新获取锁。若为递归锁，取消时可能只释放了一层，而清理函数中 `lock` 又增加一层，导致锁计数不匹配，后续 unlock 永远无法释放锁，造成死锁。因此强制要求互斥锁为普通锁。

10. **`LOWLAT_COND_SAFE_DESTROY` 编译期开关**
    此开关控制销毁行为的安全/性能权衡，默认关闭以保证极致低时延：
    - **设计动机**：引入 `active_refs` 后，`destroy` 可安全等待所有线程退出 wait，避免 use-after-free。但 `active_refs` 的原子递增/递减和出口处的 `magic` 检查在热路径上引入额外开销，对极端延迟敏感场景不可接受。因此默认关闭，仅在有安全销毁需求时显式启用。
    - **默认模式（SAFE_DESTROY 关闭）**：不编译 `active_refs` 相关代码，`wait`/`timedwait` 热路径无额外原子操作和分支，性能与引入安全销毁机制前一致。
    - **SAFE_DESTROY 模式的实现细节**（需显式启用）：
      - `active_refs` 在 `lowlat_cond_t` 结构体中紧邻 `signal_seq` 放置，利用 CPU 预取减少缓存未命中。
      - `wait`/`timedwait` 入口处检查 `magic == DESTROYING`，提前拒绝进入正在销毁的条件变量。
      - `wait`/`timedwait` 在自旋命中、futex 唤醒后检查 `magic == DESTROYING`，若条件变量正在被销毁则返回 `EINVAL`，避免后续访问已释放内存。
      - `destroy` 使用 `sched_yield` 而非 `cpu_spin_pause` 等待 `active_refs` 归零，避免在等待期间占用 CPU。
      - 取消清理函数 `lowlat_cond_wait_cleanup` 中同时递减 `active_refs`，确保取消路径不会导致引用泄漏。

---

#### 信号丢失防护的内部逻辑（开发者视角）

实现通过如下措施保证不丢信号：

- **64 位整体比较**：等待者比对的是整个 64 位 `old_seq`，即使低 32 位 futex 值重复也不会误判。
- **EAGAIN 重试**：当 `futex_wait` 因值不匹配返回 `EAGAIN` 时，等待者重新读取 64 位序列，若发现变化则视为收到信号，否则更新 futex 期望值继续等待。
- **waiter_count 递增后的再检查**：填补了"准备进内核"与"发送者检查 waiter_count"之间的竞态窗口。
- **futex_wake 不按值过滤**：Linux `FUTEX_WAKE` 按地址匹配等待者，不检查 futex 当前值。因此即使低 32 位回绕，`futex_wake` 仍能正常唤醒在该地址上等待的线程，不会导致等待者永久阻塞。
- **回绕防御性广播**：低 32 位溢出时，额外执行一次 `futex_wake(INT_MAX)` 广播唤醒所有等待者，作为防御性措施确保回绕瞬间没有等待者被遗漏。

结合上述机制，尽管存在自旋和 futex 的混合，信号丢失的概率被降至零，所有正确编写的 `while` 循环都能可靠工作。

#### 销毁安全防护的内部逻辑（开发者视角，仅 `LOWLAT_COND_SAFE_DESTROY` 模式）

- **`active_refs` 生命周期**：线程进入 `pthread_cond_wait`/`pthread_cond_timedwait` 时立即递增 `active_refs`（在解锁互斥量之前），在函数返回前递减。取消清理路径 `lowlat_cond_wait_cleanup` 中也递减 `active_refs`，确保任何退出路径都不会泄漏引用。
- **destroy 的强制疏散**：`destroy` 将 `magic` 设为 `LOWLAT_COND_DESTROYING` 后，递增 `signal_seq` 并调用 `futex_wake(INT_MAX)`，确保所有在 futex 上等待的线程被唤醒。自旋阶段的线程会在下一次读取 `signal_seq` 时发现变化并退出。
- **destroy 的安全等待**：`destroy` 循环调用 `sched_yield` 等待 `active_refs` 归零，而非忙等（`cpu_spin_pause`），避免占用 CPU。归零后设置 `magic` 为 `LOWLAT_COND_UNINIT`，此时内存可安全释放。
- **wait/timedwait 的 DESTROYING 检查**：入口处检查 `magic == DESTROYING` 拒绝新进入；自旋命中和 futex 唤醒后检查 `magic == DESTROYING`，返回 `EINVAL` 通知调用者条件变量已失效。此检查不在自旋循环内部执行，避免影响热路径性能。
- **`lowlat_cond_t` 缓存布局**：`active_refs` 紧邻 `signal_seq` 放置，两者在热路径上频繁访问，相邻布局利用 CPU 缓存行预取减少缓存未命中。
