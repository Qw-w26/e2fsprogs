# Workload 变化检测与动态 Cache Manager

## 运行机制

`FSAgent/agent/cache_manager_monitor.c` 在 FUSE 操作持有文件系统锁时采集数据。写入结束时记录新分配块数（包含零分配覆盖写）、文件逻辑偏移、文件扩展及 allocating write 的 inode 切换。普通文件创建及最后一个目录链接删除时记录生命周期事件。生命周期用创建到删除之间观察到的操作次数衡量。每个完成、进入公共锁路径的 `op_*` 请求贡献一份样本，包括无分配的元数据操作和读操作。每 inode 历史使用 4096 项有界表，碰撞时替换，未观察到创建的文件没有完整生命周期样本。

检测采用 1000 次操作的 Reference Window 和 100 次操作的 Current Window。检测周期为 100 次操作。平稳时把 Current 样本滚入 Reference，显著变化时暂时冻结 Reference，避免短时间变化进入基线。连续两次确认变化后记录检测事件并重新学习 Reference。检测事件与生成调用分别计数，因此冷却期间仍能记录变化。

8 个等权特征如下。

| 特征 | 统计定义 |
| --- | --- |
| 写入规模 | 每次写的新分配块数均值 |
| 生命周期 | 已完成生命周期的平均操作次数 |
| 顺序写 | 同一 inode 相邻写请求首尾衔接的比例 |
| 扩展比例 | 写请求增加文件长度的比例 |
| inode 交错 | 相邻 allocating write 切换 inode 的比例 |
| 删除占比 | 删除数 / (创建数 + 删除数) |
| 小写入占比 | 新分配块数不超过 2 的写入比例 |
| 大写入占比 | 新分配块数不少于 8 的写入比例 |

前两项的变化值为绝对差除以 max(reference, 1)，其余项取比例绝对差。单项变化截断为 1，综合分数为 8 项的平均值。使用 `D >= 0.20`、至少 2 项 `D_i >= 0.25`、连续 2 周期的条件。模型调用另要求距上次请求至少 1000 次操作、128 次有效分配决定和 5 秒，且没有尚未结束的生成任务。初始预实验的突变得分为 0.453，延迟约 188 次操作。正式实验保留窗口大小和 0.20 阈值，固定及小幅变化验证了此配置的误触发率。当前校准覆盖下述小写入与大写入场景，尚未进行多 workload 的阈值网格搜索。

## 生成和切换

挂载时编译并 smoke 验证内置初始 WASM 策略，按当前写入需求、邻接情况、可用连续区和距离选择块，因此挂载没有 LLM 请求。检测器达到生成条件后，在后台线程中使用容量快照和观察特征请求模型。生成线程拥有独立的候选 runtime，通过编译、WASM 加载和 smoke 校验之后将结果交给文件系统线程。网络请求超时上限为 60 秒，实际操作可以在等待期间继续进行。

LLM 输入保留 `block_size`、`total_blocks` 和 `free_blocks`，并将 8 个工作负载特征转换为英文选项。写入规模采用 `small writes`、`medium writes`、`large writes`，生命周期采用 `unknown`、`short lived`、`long lived`，比例采用 `low`、`mixed`、`high`。选项阈值写在 `cache_manager_monitor.c`。检测器及模型输入均来自当前或已完成的文件系统行为。测试驱动的 workload 名称和阶段标签用于实验结果统计。

WASM `plan_block` 新 ABI 接收原来的 `start, goal, free_mask, adjacent, remaining, recent` 以及 `file_blocks, file_sequential, file_average, small, large, sequential, interleaved, change`。比例和变化值为 0–100 的整数。旧的 3 参数与 6 参数策略仍可加载。文件规模使用 inode 已分配块数，可能包含文件的 extent 元数据。历史不足时相应统计为零。

分配路径保存生成期间最近至多 64 个真实位图观测及旧策略的实际选块偏移，至少积累 16 个样本才评估。候选仅计算同一位图上的偏移，不分配块。

对每个有效偏移使用 `2 * min(连续可用块数, 当前请求剩余块数) + 2 * 邻接标志` 评分。候选必须全部输出有效空闲块，且总分严格大于旧策略才能切换。如果生成期间再发生显著 workload 变化，则不采用过期候选。通过时原子发布策略源码，在文件系统锁内替换 active WASM runtime 并释放旧 runtime。影子评分是局部连续性代理指标，实测 I/O 性能另行报告。

## 检测实验

通过 `agent_doc/agent_scripts/oracle23_monitor.py` 在服务器的 256 MiB ext4 镜像上构造实际的 create、write、fsync、read、unlink 操作。每次读回核对字节，Agent ON/OFF 从独立同规格镜像开始。每阶段 1200 轮，突变场景的最后稳定阶段为 6000 轮。每轮暂停 5 ms 使冷却时间能正常经过，I/O 耗时统计剔除该暂停，包含创建、写入、同步、读回和删除。固定 workload 每次写 4 KiB，小幅变化中约 10% 写 8 KiB，大写入每文件连续提交两次 64 KiB 写入。脚本不会传递阶段信息给文件系统。

| 场景 | 预设变化数 | 检测数 | 延迟（次操作） | LLM 请求 | 实际切换 |
| --- | ---: | ---: | --- | ---: | ---: |
| 固定 | 0 | 0 | — | 0 | 0 |
| 小幅变化 | 0 | 0 | — | 0 | 0 |
| 突然变化 | 1 | 1 | 187 | 1 | 0 |
| 反复变化 | 3 | 3 | 187、179、171 | 1 | 0 |

按 11 个阶段分类（包含 4 个初始阶段），TP=4，TN=7，FP=0，FN=0。准确率 100%，误触发率 0%，平均检测延迟 181 次操作。切换间隔和已有生成任务限制使反复变化的 3 次检测只请求了一次模型。

两次正式模型请求均成功编译、加载并通过 smoke。突变场景的 64 个影子样本上，新旧策略总分均为 1212，评估用时 73.426 μs，保留现有策略。反复变化场景候选返回时已过期，因此拒绝。新增 C 单测通过构造旧策略选中孤立块、新策略选中邻接连续区的位图观测验证有收益时实际 runtime 指针替换，以及后续低收益拒绝。这些真实 workload 没有完成新策略切换，因而缺少实际切换前后 I/O 性能数据。正式 detector 实验之后又完成了源码发布时机调整及影子切换单测，检测阈值与统计逻辑保持一致。

| 场景及阶段 | ON（MiB/s） | OFF（MiB/s） |
| --- | ---: | ---: |
| 固定，第二阶段 | 1.857 | 1.831 |
| 小幅变化，变化后 | 1.909 | 1.873 |
| 突变，大写入 | 44.164 | 45.689 |
| 突变，最终稳定阶段 | 44.450 | 45.510 |
| 反复变化，首次大写入 | 45.494 | 44.432 |
| 反复变化，返回小写入 | 1.835 | 1.832 |
| 反复变化，最终大写入 | 45.392 | 44.699 |

8 张镜像全部通过 `e2fsck -fn`。正式实验输出位于服务器 `/opt/e2fsprogs/build/oracle23-final/`，其中 `summary.csv` 为阶段汇总，`phases.csv` 为每 200 轮操作的累计统计，`mount.log` 中记录 detection 和 shadow 事件。预实验输出位于 `build/oracle23-pilot2/`。

## ON/OFF/Oracle 对比

沿用上一轮 `oracle2_adaptive.py` 的 3 类轨迹、3 种碎片布局，每个场景三次配对试验共 27 张镜像。使用已有 fio 标定模型，使预测结果可比较。短轨迹没有达到检测器的 1000 次预热操作，因此 ON 测量的是内置初始策略。9 个 Oracle 目标均证明最优，27 张镜像 fsck 均通过，Agent 共执行 201 次选块，55 次改变默认选块，0 次回退。单组策略路径累计开销 0.175–0.223 ms。36 项布局与预测指标中，ON 相对 OFF 有 28 项改善、5 项退步、3 项持平。

各指标按场景取三组中位数，每格顺序为 OFF / ON / Oracle。

| 指标 | 老化分配 | 混合生命周期 | 动态分配 |
| --- | ---: | ---: | ---: |
| d-span 中位数（块） | 5 / 3 / 3 | 7 / 4 / 4 | 6 / 4 / 4 |
| 归一化 d-span 最大值 | 2.75 / 5.75 / 1.00 | 2.50 / 3.75 / 1.00 | 4.50 / 3.75 / 1.00 |
| extent 中位数 | 2 / 1 / 1 | 2 / 1 / 1 | 2 / 1 / 1 |
| 连续块比例 | 67% / 100% / 100% | 67% / 100% / 100% | 67% / 100% / 100% |
| 检查点 d-span 合计（块） | 59 / 71 / 30 | 106 / 108 / 53 | 63 / 45 / 26 |
| 预测请求数 | 29 / 23 / 21 | 51 / 37 / 33 | 36 / 24 / 20 |
| 预测数据 I/O 时间（ms） | 19.96 / 16.03 / 14.59 | 36.53 / 26.64 / 23.76 | 25.55 / 17.49 / 14.61 |
| 实际数据 I/O 时间（ms） | 20.34 / 21.56 / 19.05 | 26.46 / 25.73 / 25.00 | 29.39 / 28.18 / 32.61 |
| 实际吞吐（MiB/s） | 7.30 / 6.89 / 7.79 | 10.19 / 10.48 / 10.78 | 6.65 / 6.93 / 5.99 |
| P99 数据 I/O 延迟（ms） | 0.497 / 0.232 / 0.332 | 0.238 / 0.289 / 0.301 | 0.411 / 0.386 / 0.406 |

动态分配实际吞吐较 OFF 提升 4.3%，较 Oracle 提升 15.7%，但预测时间和各 Oracle 优化目标仍存在差距。老化分配实际吞吐下降 5.7%，混合生命周期实际吞吐提升 2.8%。实际吞吐受运行时开销、缓存和设备调度影响，三组配对实验的中位数无法保证普遍性能优势。

结果位于 `/opt/e2fsprogs/build/oracle23-oracle/`，其中 `comparison.csv`、`trials.csv`、`solver.csv` 和 `phases.csv` 为详细数据。

## 复现及验证

在服务器执行以下命令。

```sh
cd /opt/e2fsprogs
export LD_LIBRARY_PATH="$PWD/build/libfuse-build/lib"
export PYTHONPATH="$PWD/build/oracle2-deps"
export PKG_CONFIG_PATH="$PWD/build/libfuse/lib/x86_64-linux-gnu/pkgconfig"
(cd build && ../configure)
make -C build/fuse4fs FUSE4FS_AGENT=1 \
  WASMTIME_DIR="$PWD/build/wasmtime-v34.0.2-x86_64-linux-c-api" \
  fuse4fs fuse4fs-oracle tst_agent_policy
build/fuse4fs/tst_agent_policy
python3 agent_doc/agent_scripts/oracle23_monitor.py build/oracle23-repeat \
  --config config/Agent/env.yaml --iterations 1200
python3 agent_doc/agent_scripts/oracle2_adaptive.py build/oracle23-oracle-repeat \
  --agent-config config/Agent/env.yaml --model build/oracle22-final/model.json
```

Agent 单测通过，其中包括新 ABI、无效 WASM、成功影子切换和低收益拒绝。全仓库 `make check` 为 423 项通过、1 项失败。失败项为历史已存在的 `m_assume_storage_prezeroed`。日志见 `build/oracle23-policy-test.log`、`build/oracle23-check.log` 和 `build/oracle23-oracle.log`。
