# e2fsprogs 块分配 Agent 试跑

`fuse4fs` 在挂载前用 YAML 和 prompt 请求策略，随后在同一进程内执行块分配回调。策略选择普通 extent 文件的候选位置，libext2fs 搜索和分配空闲块并更新位图和映射。配置关闭、模型请求失败或策略校验失败时使用默认分配。策略在启动时加载一次，输入是文件系统的块大小、总块数和空闲块数。

用户 Agent 经挂载路径执行 mkdir、replace 或带偏移的 write。C benchmark 使用同一套 POSIX 调用测试 FUSE 和原生 ext4。原 Rust 中依赖 PFS 的调度器、OCC 和持久化测试没有对应的迁移项目。

## 同机缓存试跑

服务器路径为 `/opt/e2fsprogs`。每组运行三次，每轮 64 批，每批 16 次 4 KiB 操作。写入使用缓冲 I/O，计时批次内没有 fsync。热混合场景预写热读集合，计时期间的冷写会触发分配。下表为重复运行的吞吐量中位数和批次 P99 中位数，单位为 MB/s 和 ms。

| 负载 | 原生 ext4 | fuse4fs 关闭 Agent | fuse4fs 开启 Agent |
| --- | ---: | ---: | ---: |
| 顺序写 | 1957.778 / 0.258790 | 54.675 / 1.869840 | 49.410 / 3.507853 |
| 随机写 | 2701.565 / 0.055380 | 44.098 / 2.270099 | 40.065 / 2.793821 |
| 热点混合读写 | 3377.394 / 0.027895 | 48.498 / 1.976439 | 45.235 / 2.107716 |

三次启动都通过实际模型响应加载了 `reuse_window=256` 和 `prefer_sequential=true`。每轮读取并验证了写入的数据，六个 FUSE 镜像卸载后均通过 `e2fsck -fn`。用户 Agent 的实测创建写入用例也通过，文件内容为 `hello`。

历史 `tmp.md` 的三项 ext4 数值为 32.13 / 3.89、28.92 / 5.14、43.53 / 3.06。旧 workload 在计时批次内同步写回，另有直接持久化 IOPS。其余表格包含不同实验的比值或不同线程数的缓存 IOPS。以同机同口径的 buffered ext4 为对照，开启 Agent 的三项吞吐量及 P99 都落后，已足以否定超过全部指标的预测。完整 bench 未启动。

## 构建与产物

在服务器的 VPATH 构建目录配置 `../configure --enable-fuse4fs`，以 `make -C build FUSE4FS_AGENT=1` 构建，再运行 `make -C bench`。需要 libfuse 3.14 或以上，以及 libcurl、json-c 和 libyaml 开发包。实测使用服务器独立目录中的 libfuse 3.17.4。可通过 `E2FS_AGENT_CONFIG` 指定 YAML，通过 `E2FS_AGENT_PROMPT` 覆盖分配 prompt。

试跑脚本为 `agent_doc/agent_scripts/ext4-agent-trial.sh`，服务器原始输出为 `build/agent-trial.csv`。完整 C 工作负载入口为 `build/e2fs-agent-workloads DIRECTORY`。

`make check` 中 423 项文件系统回归测试成功，`m_assume_storage_prezeroed` 计得 232 个已占用扇区，期望值为 224。该测试调用 `mke2fs`，日志保存在服务器的 `build/agent-check.log`。
