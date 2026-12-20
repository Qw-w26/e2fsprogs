# Cache manager 检测参数校准与 MCP 文件工具

## 采样与回放

在服务器上使用真实 fuse4fs 挂载，从完成的文件系统操作采集计数。每条记录包含操作序号、完成时的单调时钟秒数、累计分配决定数和计算八项特征所需的原始计数。校准模式保留正常的检测逻辑，记录轨迹期间关闭模型请求。回放使用实际操作顺序和检测算法的固定参考窗口、冻结及重建规则，阶段标签仅用于计算结果。调用门槛按记录的分配数、操作数和时间回放，已开始的模型任务分别假设持续 0 秒和 30 秒。

预实验每阶段执行 650 轮，复测分别使用 720 和 685 轮，并更换小幅波动的随机种子。每批包含固定、小幅变化、突然切换、反复切换和短脉冲五组。短脉冲是在小写入中插入八轮大写入，实测约 160 次 FUSE 操作。每批标注四次持续变化，其余十阶段作为负例。流水线校验读取内容，并对卸载后的每张镜像执行 `e2fsck -fn`。

扫描参考窗口 600、1000、2000 次操作，当前窗口 50、100、200 次操作，综合阈值 0.10、0.20、0.30，以及连续确认 1 至 3 个周期。以下为回放中有代表性的组合。各组漏报均为零，延迟统计取四次持续变化中的最大值。

| 参考 / 当前窗口 | 阈值 | 连续周期 | 预实验误报 | 预实验最大延迟 | 复测误报 | 复测最大延迟 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1000 / 100 | 0.20 | 2 | 1 | 189 | 1 | 223 |
| 1000 / 100 | 0.20 | 3 | 0 | 289 | 1 | 323 |
| 1000 / 100 | 0.30 | 2 | 1 | 189 | 0 | 229 |
| 1000 / 100 | 0.30 | 3 | 0 | 289 | 0 | 329 |
| 1000 / 200 | 0.30 | 3 | 0 | 683 | 0 | 657 |

在两批回放中均滤掉短脉冲且检出全部持续变化的组合里，选用最大延迟较小的 `0.30 / 3`。参考窗口 600、1000、2000 在该组合下的结果相同，保留 1000。第三批使用新参数直接挂载验证，四次持续变化全部检出，四次延迟分别为 259、259、353、317 次操作，十个负例没有触发。

调用门槛扫描操作间隔 500、1000、15000 次，分配间隔 64、128、1024 次，冷却 0、5、15 秒。此处保留 1000 次操作、128 次分配和 5 秒。使用 30 秒模型时长时，该组合在突变和反复场景中各调用一次，三组负例均为零。采用 15000 次操作门槛会拦掉本次突变的唯一一次调用。使用 0 秒模型时长时，所选门槛在反复场景允许三次调用，说明实测间隔与任务占用时间共同决定调用频率。这些轨迹对若干较低的门槛取值结果相同，无法进一步区分其中的最优值。

在已编译的服务器目录运行以下命令可重建回放矩阵。输出名应指向尚未创建的目录。

```sh
cd /opt/e2fsprogs
export LD_LIBRARY_PATH="$PWD/build/libfuse-build/lib"
export PYTHONPATH="$PWD/build/oracle2-deps"
python3 agent_doc/agent_scripts/oracle23_monitor.py build/cal-pilot \
  --config config/Agent/env.yaml --calibration --iterations 650 \
  --cases fixed minor sudden repeated pulse
python3 agent_doc/agent_scripts/oracle23_monitor.py build/cal-repeat \
  --config config/Agent/env.yaml --calibration --iterations 720 --seed 57 \
  --cases fixed minor sudden repeated pulse
python3 agent_doc/agent_scripts/oracle23_calibrate.py \
  build/cal-pilot build/cal-repeat >build/calibration.csv
```

原始数据位于服务器 `build/doc2-pilot/`、`build/doc2-holdout/` 和 `build/doc2-calibrated/`，参数回放表为 `build/doc2-calibration.csv`。

## 运行时切换与文件操作

Cache manager 的候选生成仍由 `FSAgent/agent` 的检测器和后台线程执行。模型响应须包含唯一的 `files.policy.c` 源码项。分配回调持有运行时互斥锁直到完成活动 WASM 调用。候选评分及指针交换持有同一把锁，因此交换后可以回收旧运行时。FUSE 仍通过文件系统锁保护位图和采样状态。

开启模型请求的突变实验触发一次生成，候选通过编译、加载和 smoke 验证。64 个影子样本的新旧得分均为 1212，保留原策略。日志见 `build/doc2-live/sudden-on/mount.log`。

通用文件操作由独立的 stdio MCP 入口提供，工具名为 `apply_file_operation`。调用方将模型生成的 `operation`、`path` 及对应操作的 `content`、`offset` 作为 JSON 参数传递。支持 `mkdir`、`replace`、`write`，服务器启动参数指定路径根目录。MCP 使用已有文件执行器，也保留原演示程序的命令行入口。

```sh
make -C bench ../build/e2fs-user-agent-demo
build/e2fs-user-agent-demo --mcp /path/to/mountpoint
```

服务器完成 MCP 握手、工具发现、创建目录、替换文件、按偏移写入和拒绝负偏移测试。新策略单测通过，并在移除切换端加锁的对照构建中失败。两组 benchmark 构建及 Agent 单测构建使用警告即错误设置。全仓库 `make check` 为 423 项通过、1 项失败，失败项 `m_assume_storage_prezeroed` 与上轮相同。
