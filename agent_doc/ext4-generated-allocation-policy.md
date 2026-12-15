# Page Cache 块分配的生成策略

启用配置后，fuse4fs 在启动时请求一次策略。提示词要求 Agent 在 1 分钟内返回 C 源码和文件编辑。宿主在仓库的 `agent_workspace` 应用相对路径编辑。字符串创建或替换文件，`null` 删除文件，嵌套编辑限定在工作区的现有目录，目录遍历拒绝符号链接。入口文件为 `policy.c`，单次启动无需重新读取它，分配路径也无需读取策略文件。

`FSAgent/tests/validate.c` 用 Clang 和 LLD 把 C 编译为 WebAssembly，并用 Wasmtime 检查和加载 `allocate_block`。`FSAgent/tests/smoke.c` 通过 libext2fs 执行一次最小分配，检查返回块和位图、空闲块计数的变化，再释放该块。两步都通过后，fuse4fs 才在进程内启用策略。

策略从最多 64 个块的位图窗口选择一个空闲块。原目标附近没有可用块时，libext2fs 将窗口移至下一段可用空间。启动、编译、加载、分配校验或运行失败时沿用源码中的顺序搜索，默认搜索窗口为 256 块。运行异常会禁用当前挂载的生成策略。libext2fs 处理实际的分配记账与 extent 更新。两个 bench 程序输出各工作负载的 `fallbacks`，通过挂载根目录的 `user.e2fs_agent.fallbacks` 采集，采集耗时在计时区间之外。

## 服务器验证

在服务器 VPATH 构建中使用 `FUSE4FS_AGENT=1 WASMTIME_DIR=/path/to/wasmtime-c-api`。运行时依赖 Linux、Clang、LLD、GNU `timeout` 和 Wasmtime。服务器验证使用 Clang/LLD 14、Wasmtime C API 34.0.2 和 libfuse 3.17.4。

策略测试以 `-Werror` 构建，并测试合法策略、语法错误、缺失导出、签名错误、非法块、运行陷阱、执行预算耗尽和启用后失败。另用不存在的配置文件挂载，顺序写、随机写和热点混合分别记录了 256、256 和 208 次回退，数据核对与卸载后的 `e2fsck -fn` 均通过。

使用实际模型和 `config/Agent/env.yaml` 试跑三轮，每项 64 批，每批 16 次 4 KiB 缓冲 I/O。表中为吞吐量中位数（MB/s）及批次 P99 中位数（ms）。

| 负载 | 同机原生 ext4 | fuse4fs Agent 关闭 | fuse4fs Agent 启用 | Agent 回退合计 |
| --- | ---: | ---: | ---: | ---: |
| 顺序写 | 2279.957 / 0.133616 | 51.515 / 3.371822 | 47.396 / 2.381517 | 0 |
| 随机写 | 2738.595 / 0.055338 | 45.881 / 2.033249 | 37.905 / 2.731841 | 0 |
| 热点混合读写 | 3329.664 / 0.031811 | 40.837 / 2.867498 | 38.939 / 2.275591 | 0 |

三轮均自动启用了生成策略，六个 FUSE 镜像均通过 `e2fsck -fn`。与历史 `pfs/myfile/demo3/tmp.md` 的三个数字直接比较，热点混合吞吐量为 38.939 MB/s，低于历史原生 ext4 的 43.53 MB/s。历史记录还包含不同写回口径的持久化指标、性能比值和不同并发度的缓存 IOPS，无法从本次试跑直接推算。同机同口径的三项吞吐量和三项 P99 也都低于原生 ext4 的表现，因此没有启动完整 bench。

服务器原始 CSV 位于 `/opt/e2fsprogs/build/agent2-final-trial.csv`，完整回归日志位于 `/opt/e2fsprogs/build/agent2-final-check.log`。

`make check` 有 423 项文件系统回归通过。已记录的 `m_assume_storage_prezeroed` 仍失败，实际占用 232 个扇区，期望为 224。
