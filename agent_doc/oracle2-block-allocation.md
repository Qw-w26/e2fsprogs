# Oracle 2 块分配实验

## 复用 Chopper

参考服务器 `/opt/chopper` 的 `ef41fc4`。`README.md`、`conf/template.conf` 和 `src/chpConfig.py` 提供了设计参数与输入格式。适配器支持导入 `src/designs/design.sample` 同格式的因子表，也能按固定种子生成 Latin Hypercube Sampling（LHS）。导入后按本实验的取值范围解释各因子。写入块顺序、分块扩展和同步点参考 `src/pyWorkload/exp_design.py`、`workload_builder.py`、`src/filefiller.cpp`，镜像复用参考 `src/exp_executor.py`。

Chopper 的 `src/get-ext4-extents.py` 通过 `MWpyFS/Monitor.py` 读实际 extent，并以物理地址的首尾边界计算 d-span。这里直接用 libext2fs 读取镜像中的 extent 和块位图。统计口径参考 `vis-analysis/doc/reproduce.Rmd`、`fig-3.cdfs-ext4-xfs.r` 和 `fig-5.tail-distribution.r`。本实验用每组的最大 normalized d-span 做分层尾部统计。Chopper 的 ext4 extent 计数包含内部节点，本实验的 `leaf_extents` 采集磁盘上的数据 extent。 [Chopper ef41fc4](https://github.com/junhe/chopper/tree/ef41fc4)

## 实验设计

- 12 组 LHS，种子 2102。每组扫描 3–6 个 4 KiB 块的文件、2–4 个同时存活文件、三种空闲空间布局、逐文件或交错或反向交错写，以及每次 1 块到整文件的扩展粒度。
- 每组使用 4 MiB ext4 镜像。守卫文件将空闲区域划成一个连续区、若干较长区或若干短区。两个 fuse4fs 模式从同一镜像复制并按固定种子交替运行顺序。每组先创建和写入文件，再同步、读取、记录布局并删除第一个文件。后续新文件可以复用已释放的块。剩余文件读回校验内容并记录布局。
- 求解器在首写到删除的生命周期内为每个逻辑数据块保留一个地址，并约束同时存活的数据块占用不同的初始空闲块。目标优先最小化完整轨迹的预测数据 I/O 时间，再最小化检查点的 d-span 总和。CP-SAT 输出最优状态、目标值和下界。求解范围为固定地址的数据块，目录、extent 树元数据、缓存行为与设备队列由实际重放覆盖。
- 设备模型使用服务器 ext4 上 32 MiB 临时文件的 fio 单队列直接 I/O 标定。随机 4 KiB 请求估算读写固定成本，连续 256 KiB 吞吐量估算每字节成本。每个数据操作中的每段正向连续块记作一次预测请求。理想参考给每个文件单独分配连续块，d-span 为文件块数。它提供理论下界。Oracle 另受各组真实空闲块位图和生命周期约束。
- d-span 使用块单位，等于最大与最小已映射物理块的差加一，乘以 4096 得字节跨度。dense workload 的理想 d-span 为文件块数，normalized d-span 为两者之比。连续块比例计算逻辑相邻且物理地址正向连续的块对占已映射相邻机会的比例。文件内部碎片使用每文件的物理连续段数和逻辑空洞块数，布局分散程度使用跨度减去已映射块数。
- 实际设备请求由独立的 direct-I/O loop 设备完成计数，包括数据和元数据，在布局采样之外按重放操作采集。底层云盘可能合并 I/O。P99 是应用的读写系统调用延迟，吞吐量按读写字节除以读写和显式 fsync 耗时之和计算。重放保留缓存。Oracle 和连续参考只填模型列。

## 复现

使用已启用 Agent 的 fuse4fs VPATH 构建及服务器已有 YAML。实验需要可用的 FUSE、loop 设备及 fio。

```sh
cd /opt/e2fsprogs
make -C bench/oracle_block_allocator
python3 -m pip install --target build/oracle2-deps ortools==9.11.4210
PYTHONPATH=build/oracle2-deps LD_LIBRARY_PATH=build/libfuse-build/lib \
  python3 agent_doc/agent_scripts/oracle2.py build/oracle2-rerun \
  --agent-config config/Agent/env.yaml --samples 12 --seed 2102
```

也可以传入 `--design /opt/chopper/src/designs/design.sample`。首次运行使用新目录。中断后用原参数加 `--resume`，保留已完成的组和 fio 标定，从第一个未完成的组继续。`design.csv` 和 `factors.csv` 保留输入，`files.csv` 记录每文件布局，`trials.csv` 记录预测值与实测值，`solver.csv` 记录求解证明，`sensitivity.csv` 保留按因子分层的配对差距与尾部计数。各组目录中的 `trace.txt`、`free.json`、`maps.json` 和 `events.csv` 可定位到操作和块地址。

## 服务器结果

12 组各采集 4 种布局，共 48 个文件样本每种布局。24 张实际分配的镜像均通过 `e2fsck -fn`，12 组 Oracle 的目标值均等于求解下界。首次试跑发现连续空闲区跨过了 ext4 元数据，最终结果使用修正后的镜像重新采集。一次 Agent 启动未加载策略，续跑从该组重新开始并保留此前完成的四组。最终 12 次策略加载均成功，运行时分配回退为 0。

| 指标 | Agent 关闭 | Agent 开启 | 连续参考 | Oracle |
| --- | ---: | ---: | ---: | ---: |
| 文件 d-span 中位数（块） | 6 | 6 | 5 | 5 |
| 文件 normalized d-span 中位数 | 1.00 | 1.00 | 1.00 | 1.00 |
| 各组最大 normalized d-span 的中位数 | 4.33 | 4.33 | 1.00 | 1.00 |
| 文件物理连续段数中位数 | 1 | 1 | 1 | 1 |
| 文件数据 extent 数中位数 | 1 | 1 | — | — |
| 连续块比例中位数 | 100% | 100% | 100% | 100% |
| 逻辑空洞块数中位数 | 0 | 0 | 0 | 0 |
| d-span 内的分散块数中位数 | 0 | 0 | 0 | 0 |
| 预测数据请求数合计 | 213 | 213 | 156 | 173 |
| 预测每组数据 I/O 时间中位数（ms） | 11.55 | 11.55 | 7.43 | 8.80 |
| 预测吞吐量中位数（MiB/s） | 12.58 | 12.58 | 14.56 | 14.56 |
| 实际 loop 请求数，读 / 写 / flush 合计 | 0 / 194 / 48 | 0 / 194 / 48 | — | — |
| 实际每组读写 P99 的中位数（ms） | 0.328 | 0.339 | — | — |
| 实际吞吐量中位数（MiB/s） | 14.29 | 13.88 | — | — |

Agent 开关两侧 12 组的逐块物理地址完全一致，各执行 156 次应用数据读写。读请求由缓存满足。12 次启动返回的策略源码哈希各异，因此数据反映逐次生成策略的结果。

按空闲区分组，Agent 的组内最大 normalized d-span 中位数在连续区、较长区和短区分别为 1.00、4.33、17.33，相比 Oracle 多出的预测请求数中位数分别为 0、0、6.5。按写入顺序分组，反向交错为 13.75 和 7，普通交错为 4.33 和 0，逐文件写为 1.00 和 0。两组每次只扩展一个块的实验均落入上尾，同时都使用了短空闲区。样本量和因子重叠限制了对各因子独立效应的判断。

最大预测请求差出现在短空闲区、4 个存活文件、每次 1 块的反向交错扩展。该组 Agent 的最大 normalized d-span 为 41.8，Oracle 为 6.4，预测请求由 50 降到 35。另一个短空闲区用例中，Oracle 把请求数由 20 降到 13，最大 normalized d-span 从 15.0 增至 20.33，体现了以预测请求成本为首要目标的取舍。

原始数据位于服务器 `/opt/e2fsprogs/build/oracle2-verified/`，运行日志位于 `/opt/e2fsprogs/build/oracle2-verified.log`。全仓库回归首次为 422 通过、2 失败，复跑后为 423 通过，剩余此前已记录的 `m_assume_storage_prezeroed` 失败。
