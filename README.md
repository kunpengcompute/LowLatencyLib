# LowLatencyLib

低延迟条件变量库，通过 `LD_PRELOAD` 无侵入替换 glibc `pthread_cond_*` 实现，采用 futex + 自适应自旋策略降低等待/唤醒延迟。

## 约束
查看文档：[constraints_des.md](cond/docs/constraints_des.md)

## 快速开始

### 1. 编译

```bash
cd cond
make                          # Release 版本 (liblowlatcond.so)
make BUILD_TYPE=Debug         # 调试版本 (liblowlatcond_debug.so)
make BUILD_TYPE=Trace         # Trace 版本 (liblowlatcond_trace.so)
make BUILD_TYPE=ASAN          # ASan 版本 (liblowlatcond_asan.so)
make BUILD_TYPE=UBSAN         # UBSan 版本 (liblowlatcond_ubsan.so)
make both                     # 编译所有版本（Release + Debug + Trace + ASan + UBSan）
```

或使用一键构建打包脚本：

```bash
./build_and_package.sh        # 编译所有版本并打包为 liblowlatcond.tar.gz
```

### 2. 使用

无需修改应用代码，通过 `LD_PRELOAD` 注入即可：

```bash
LD_PRELOAD=./liblowlatcond.so ./your_application
```

### 3. 安装（可选）

```bash
make install                  # 复制到 /usr/local/lib/ 并执行 ldconfig
```

安装后无需 `LD_PRELOAD`，系统自动加载。

## 构建版本说明

| 版本 | 输出文件 | 说明 |
|------|---------|------|
| Release | `liblowlatcond.so` | 生产使用，`-O3` 优化 |
| Debug | `liblowlatcond_debug.so` | 启用 `LOWLAT_COND_DEBUG_ENABLE`，输出详细调试日志到 stderr |
| Trace | `liblowlatcond_trace.so` | 启用 `LOWLAT_COND_USE_TRACE`，记录事件时间打点到 `/tmp/cond_trace.log` |
| ASAN | `liblowlatcond_asan.so` | AddressSanitizer，检测内存错误 |
| UBSAN | `liblowlatcond_ubsan.so` | UndefinedBehaviorSanitizer，检测未定义行为 |

## 环境变量

| 变量 | 说明 | 示例 |
|------|------|------|
| `LOWLAT_COND_WHITELIST` | 线程白名单，逗号分隔。仅白名单内线程走低延迟路径，其余回退到原生实现 | `LOWLAT_COND_WHITELIST=worker,main` |
| `LOWLAT_COND_TRACE` | 设为 `1` 启用 Trace 日志（需使用 Trace 版本库） | `LOWLAT_COND_TRACE=1` |

### 白名单模式

白名单支持精确匹配和通配符模式（`*`、`?`，遵循 `fnmatch` 规则）：

```bash
LOWLAT_COND_WHITELIST=worker,main       LD_PRELOAD=./liblowlatcond.so ./app   # 精确匹配
LOWLAT_COND_WHITELIST='worker*,*helper'  LD_PRELOAD=./liblowlatcond.so ./app   # 通配符匹配
```

不设置 `LOWLAT_COND_WHITELIST` 或设为空时，所有线程均走低延迟路径。

## 配置宏

在 `include/lowlat_cond.h` 顶部修改，需重新编译生效：

| 宏 | 默认 | 说明 |
|----|------|------|
| `LOWLAT_COND_THREAD_WHITELIST` | 启用 | 线程白名单路由功能 |
| `LOWLAT_COND_CANCEL_THREAD` | 启用 | 支持线程取消（pthread_cancel） |
| `LOWLAT_COND_SPIN_SCHED_YIELD` | 启用 | 自旋阶段定期 sched_yield |
| `LOWLAT_COND_DEBUG_ENABLE` | 关闭 | 调试日志（Debug 版本自动开启） |
| `LOWLAT_COND_USE_TRACE` | 关闭 | Trace 功能（Trace 版本自动开启） |
| `LOWLAT_COND_STRICT_CHECKS` | 关闭 | 严格参数校验 |
| `LOWLAT_COND_SPIN_ADJUST` | 关闭 | 自适应自旋调整 |
| `HW_CLOCK_GETTIME` | 启用 | ARM64 硬件计数器加速超时检测 |

## Trace 日志分析

使用 Trace 版本运行后，事件日志写入 `/tmp/cond_trace.log`：

```bash
LOWLAT_COND_TRACE=1 LD_PRELOAD=./liblowlatcond_trace.so ./your_app
```

使用 `parse_trace.py` 将日志转为紧凑 CSV（每列一个事件，按时间排序）：

```bash
python3 parse_trace.py        # 生成 output_compact.csv
```

## 许可证

本项目采用木兰宽松许可证，第 2 版（Mulan PSL v2），详见 [LICENSE](LICENSE)。
