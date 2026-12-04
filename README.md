# 基于静态优化结果的二进制程序间接函数调用在线重定向加速方法及系统

> 学号：51295903048
> 姓名：李嘉璇
> 课程名称：系统优化课程项目二
> 完成日期：2026-12-04

## 一 背景技术
在数据库服务、编译器、虚拟机等大型服务器端应用中，程序大多以二进制形式交付。对于这类系统，由于源代码不可得或重新构建应用的成本过高，直接在二进制层面实施优化已逐渐成为提升运行时性能的重要技术路径。近年来，以LLVM-BOLT为代表的静态后二进制优化工具已经能够结合采样剖面信息（profile），对函数布局、基本块布局以及分支行为进行调整。与此同时，面向运行阶段的在线二进制优化研究也在不断发展。OCOLOS将原本离线执行的基于剖面引导的代码布局优化扩展到正在运行的进程上，使优化所使用的剖面信息始终与当前执行行为及目标代码保持一致，从而进一步改善指令局部性与运行效率；AOBO则面向AArch64平台设计了快速切换的在线二进制优化机制，使程序在运行过程中能够从原始代码版本切换到优化后的代码版本。上述工作表明，运行时改变代码执行路径并将控制流导向优化版本，在服务器端需要长时间运行的程序中具有一定的潜在收益与工程可行性。

尽管如此，静态重写方法的作用时机导致了其固有的局限性。静态重写通常在程序启动之前完成，其主要依据是离线采集的剖面信息和二进制文件中的静态控制流结构。即使优化后的函数布局和代码布局生成完成，程序运行时的动态目标解析行为并不会自动随之改变。对于直接调用而言，调用目标在静态阶段通常是明确的，重写工具可以直接修改调用目标并通过地址映射关系将其切换到优化后的函数版本；然而对于间接函数调用，目标地址需要在运行时由寄存器或内存寻址表达式动态计算得到，静态阶段难以准确确定其跳转目标。

图1直观展示了这一问题的基本形式。图中左侧为优化前的代码布局，其中既包含对函数 A 的直接调用，也包含通过寄存器rax发起的间接函数调用。右侧为静态重写后的代码布局，系统生成了 A_opt、B_opt、C_opt 等优化后的函数版本，并维护了从原始函数地址到优化后函数地址的映射关系。对于直接调用，静态重写工具可以在代码中显式地将调用目标替换为 A_opt；但对于 call rax 这类间接函数调用，rax 中保存的目标地址仍然是 A 的地址。在这种情况下，即使优化后代码布局中已经存在 A_opt，程序运行时仍会沿着间接函数调用路径进入A，而不是A_opt。若不处理这一问题，静态重写生成的优化函数版本将无法被部分高频间接函数调用路径有效使用，整体的优化收益也不能被充分释放。

**图1 静态重写前后间接函数调用目标未自动迁移的问题**

![alt text](./images/image.png)

间接函数调用在现代软件体系中广泛存在。函数指针、虚函数机制、回调注册框架、插件系统以及解释器内部的动态分派逻辑，均依赖于间接函数调用来完成控制流转移。在数据库系统这一具体场景下，此类调用不仅频次较高，而且往往集中于长时间运行的事务处理路径上。 因此，研究如何在静态重写完成之后进一步对间接函数调用实施在线重定向，一方面能够弥补现有静态后二进制优化方法对间接函数调用路径支持不足的问题，另一方面也有助于更充分地释放布局优化所带来的潜在收益。


## 二 项目已有框架

XOBO（X86-64 Online Binary Optimizer）源自 OCOLOS，是面向 Linux x86-64服务器程序的在线二进制优化系统。它在目标程序运行期间：

1. 启动并采样未经修改的服务器二进制；
2. 使用 LLVM BOLT 生成优化后的函数布局；
3. 提取 BOLT 优化后的函数机器码及 original→moved 的函数地址映射；
4. 用 ptrace 暂停目标进程线程；
5. 将 `libReplacement.so`（本项目的工具库函数） 注入目标进程；
6. 在运行时安装优化函数、替换直接调用的跳转目标；
7. 恢复目标进程并用 sysbench 测量吞吐与延迟。

测试的主要工作负载是 MySQL `mysqld`，benchmark 是 16 线程、300 秒的
sysbench OLTP read-only，机器路径和命令以 `config.json` 为准。


## 三 技术栈与构建产物

- 语言：C++17、少量运行时生成的 x86-64 机器码、Python 分析脚本。
- 构建：CMake，默认 `-O3 -g -Wall`。
- 关键依赖：Linux perf、libunwind、Boost.Serialization、abseil、libelf、
  自定义 LLVM BOLT/perf2bolt、ptrace。
- 主要产物 **（黑体部分为本课程项目新增或完善的部分）**：
  - `build/bin/Tracer`：主流程驱动器
  - `build/bin/ExtractCallSites`：直接调用站点静态提取
  - **`build/bin/ExtractIndirectCallSites`：间接调用站点静态提取。**
  - **`build/bin/ExtractIndirectSiteWeights`：辅助权重工具；当前核心 LBR
    流程已在 `Benchmark.cpp` 内完成，采集热的间接站点的target profile信息**
  - **`build/bin/BoltInstrumentor`：BOLT 辅助工具**
  - **`build/lib/libReplacement.so`：预加载并在目标进程内执行替换的库**

常用构建与测试：

```bash
cd ~/xobo-master/build
cmake ..
cmake --build . -j2
ctest --output-on-failure
```

只改某个 header/emitter 时，优先构建并运行对应测试，再运行完整 CTest。

## 四 技术方案（本课程项目的主要框架）
### 4.1 理论层面
从模块划分的角度看，本系统由离线提取模块、静态重写模块、在线注入模块、候选站点选择模块以及在线重定向模块五个部分构成，图2展示了各个模块间的协同工作机制。首先，离线提取模块负责对待优化的原始二进制文件进行静态分析，识别其中的间接函数调用站点，提取相关静态信息，并分析目标程序中的可用代码空间，为后续辅助代码区域的安全分配提供约束条件；静态重写模块负责结合程序运行行为信息对原始二进制程序进行优化，生成优化后的二进制文件，并建立原始函数位置（即函数入口地址）与优化函数位置之间的对应关系，同时形成后续在线优化所需的调用热度等辅助信息；在线注入模块负责在目标程序运行期间建立运行控制和代码加载环境，将静态阶段生成的优化代码及相关数据加载至目标进程地址空间；候选站点选择模块负责基于间接函数调用站点信息优先选择执行频率较高、实际调用目标比较集中且经常访问的目标函数存在优化版本的站点进行安装，而对低频或无法安全修改的站点保持原路径执行，从而降低后续在线重定向过程的安装成本；在线重定向模块针对所有筛选出的站点建立新的控制流路径，使运行时确定的间接函数调用目标能够转向相应的优化函数版本。通过上述模块协同工作，本发明将静态二进制重写结果与运行时动态间接函数调用行为相结合，使静态阶段无法直接完成目标迁移的间接函数调用能够在程序运行期间转移到对应优化结果。此外，本发明还设置了分级诊断与优化反馈机制，根据运行目的提供性能运行和诊断运行两种可选择的运行模式。图3展示了该机制的设计框架，其中性能运行方式用于测量系统实施在线重定向后的实际负载性能，其运行时路径不执行详细的日志输出和完整的目标画像统计；诊断运行方式用于获取站点安装情况以及已安装站点的实际运行行为，所获得的诊断信息可为后续优化轮次筛选站点、调整安装策略以及确定热点目标等过程提供依据。

**图2 五个模块间的协同工作机制实现原理图**

![alt text](./images/image-1.png)

### 4.2 实践层面（参照src目录）

#### 4.2.1 Driver

- `src/Driver/Tracer.cpp`
  - `TracerProcess::run()` 是主入口；
  - 启动目标服务器、决定 fresh BOLT 或 reuse、准备数据、暂停线程、注入。reuse 模式注入完成后再运行 benchmark；
- `src/Driver/ExtractCallSites.cpp`是原项目的主要工作内容，负责提取可替换跳转目标的直接调用站点及其元信息；
- `src/Driver/ExtractIndirectCallSites.cpp`是本项目应用间接调用优化时需要采集的间接调用站点及其元信息；
- `src/Driver/ExtractIndirectSiteWeights.cpp`是本项目应用间接调用优化时需要采集的间接调用站点的跳转目标热度信息，供后续安装策略提供profile数据。

**图3 离线提取模块的实现原理图**

![alt text](./images/image-3.png)

#### 4.2.2 Analysis

- `src/Analysis/Benchmark.cpp`
  - `Optimizer::run_benchmark()`：等待 20 秒后启动 sysbench，并将 stdout覆盖写入 `directories.results_dir/benchmark_output.txt`；
  - `Optimizer::run_perf_record()`：收集 BOLT cycles/LBR 数据和专用间接调用 LBR 数据；
  - `Optimizer::run_perf_script()`：解析专用 LBR brstack，输出站点权重和 long-site site→target 分布；
  - `Optimizer::run_perf2bolt()`、`run_llvmbolt()`：生成 BOLT 优化后的二进制。
- `include/xobo/Analysis/LbrProfile.hpp`
  - 生成专用 perf 命令、解析 LBR branch stack、按 site 内 hits 排 target。
- `src/Analysis/ExtractMachineCode.cpp`
  - 从 BOLT 二进制提取需要注入的机器码。

**图4 静态重写模块的实现原理图**

![alt text](./images/image-4.png)

#### 4.2.3 Core

- `src/Core/Runtime.cpp`
  - 优先读取 `XOBO_CONFIG` 指定的配置；未设置时保持原有 `config.json`
    搜索顺序。随后展开 `directories.tmp_file.*`，拼接`LD_PRELOAD`，启动目标服务器；
- `src/Core/Infrastructure.cpp`
  - `DataProcess::pre_process()`：fresh BOLT 后生成运行时替换数据；
  - `DataProcess::reuse_bolt_artifacts()`：复用 `bolted_func_map.bin`；
  - `DataProcess::post_process()`：准备未移动函数与调用站点数据。
- `src/Core/Communication.cpp`：Tracer 与注入库之间传递数据目录。
- `src/Core/WriteFiles.cpp`：二进制函数/映射数据写出。

**图5 在线注入模块的实现原理图**

![alt text](./images/image-5.png)

#### 4.2.4 Instrumentation

- `src/Instrumentation/PtracePause.cpp`
  - 枚举并暂停所有线程，寻找安全线程，执行注入库入口，再恢复执行。
- `src/Instrumentation/ReplaceFunction.cpp`
  - 最多改动的文件；负责载入 BOLT 产物、映射新函数、生成 trampoline、
    修补站点、记录安装和跳过原因；
  - 阅读时必须先用 `rg` 定位符号，再读取局部范围，不能默认整文件扫描。
- `include/xobo/Instrumentation/HotInlineEmitter.hpp`
  - 当前 Top1/Top2 long-site inline-cache 汇编码生成与 rel32 后置修补。
- `include/xobo/Instrumentation/IcallLbrReuseMode.hpp`
  - `XOBO_REUSE_BOLT + XOBO_ICALL_TOPK` 自动 LBR reuse 的决策规则。
- `include/xobo/Instrumentation/IcallProfiledSiteSelection.hpp`
  - 按热度顺序从有有效画像的站点集合中选择 TopK。
- `include/xobo/Instrumentation/FastMapConfig.hpp`、`FastMapLayout.hpp`
  - 旧全局 fast-map 容量、布局和目标热度排序逻辑；当前自动 LBR
    long-site 模式的 cache miss 不进入该哈希表。
- `include/xobo/Instrumentation/GuardedNopIsland.hpp`
  - 短站点实验的 NOP island 支持；当前研究方向不启用。

**图6 在线重定向模块的实现原理图**

![alt text](./images/image-6.png)

#### 4.2.5 Utils 与 Tools

- `src/Utils/CommandPattern.cpp`、`Utils.cpp`：命令执行、字符串等通用功能。
- `src/Tools/BoltInstrumentor.cpp`：BOLT 辅助流程。

## 五 配置信息

默认为项目`xobo-master/config.json`；多工作负载实验可用 `XOBO_CONFIG=/absolute/path/config.json`显式选择配置，当前重要配置语义：

- `binaries.*`：perf、nm、objdump、numactl、taskset、perf2bolt、llvm-bolt、
  server 的实际路径。
- `directories.tmp_data_dir`：运行产物目录，当前通常为 `xobo_data/`。
- `directories.lib`：`libReplacement.so` 所在目录。
- `commands.server_cmd`：mysqld 启动命令。
- `commands.run_benchmark_cmd`：当前 16 线程、300 秒、每秒报告一次的
  sysbench read-only 命令。
- `generals.perf_profile_time`：当前为 80 秒。
- `generals.bind_core`、`bind_numa`：服务器/采样亲和性设置。
- `generals.BOLT_Param`：当前 BOLT 布局参数。

通过 `RuntimeEnvironment` 读取配置，一些数据分析的脚本文件：

- `scripts/run_workload_experiment.py`：BASE/XOBO 启动、依赖检查和产物归档；
- `scripts/analyze_workloads.py`：sysbench、pgbench、YCSB 指标及 XOBO/LBR 机会分析；
- `docs/workloads/`：各工作负载准备步骤与统一对照实验协议。


## 六 Fresh profiling/BOLT & Tracer流程

**图7 实施例1的实现方案**

![alt text](./images/image-7.png)

**图8 实施例2的实现方案**

![alt text](./images/image-8.png)

基础命令：

```bash
cd ~/xobo-master/build
./bin/Tracer
```

注意，这里的前提是`./bin/ExtractCallSites`、`./bin/ExtractIndirectCallSites`、`./bin/ExtractIndirectSiteWeights`均已运行完毕，并生成了相应的profile等数据文件和目标二进制文件。启动tracer进程后，当前 `Optimizer::run()` 的关键时序：

- 异步启动 benchmark；
- BOLT profile：`cycles:u + -j any,u`，通常按配置采 80 秒；
- 专用间接调用 LBR profile：

   ```text
   br_inst_retired.indirect:u
   -j ind_call,u
   -p <mysqld-pid>
   -c <XOBO_LBR_ICALL_PERIOD，默认1024>
   ```

   通常会再采集 80 秒；两段采样是顺序执行，不是同一份 perf 数据。
- 解析 `lbr_icall_perf.data`，生成 `perf_script_sites.txt` 和
   `lbr_indirect_call_site_targets.txt`；
- `perf2bolt` 生成 `perf.fdata`；
- `llvm-bolt` 生成 `server.bolted` 和函数信息；
- `pre_process()` 写出 BOLT 函数、orig→moved 映射等；
- 暂停并注入替换代码。

专用 LBR 的价值：同时获得 site 热度和site→target 分布；普通 cycles profile 主要服务 BOLT 布局，不能等价地提供每个间接调用的目标分布。

## 七 理论创新点：Canonical reuse + long-site inline-cache 流程（相当于本项目的一种加速创新方法）

**图9 跳板分批处理逻辑**

![alt text](./images/image-9.png)

当前实验命令：

```bash
cd ~/xobo-master/build
XOBO_REUSE_BOLT=1 \
XOBO_ICALL_TOPK=1000 \
./bin/Tracer
```

自动模式启用条件：

- 存在 `XOBO_REUSE_BOLT`；
- `XOBO_ICALL_TOPK` 被显式设置为正整数；
- `xobo_data/lbr_indirect_call_site_targets.txt` 存在且非空；
- `bolted_func_map.bin` 可读且含有效映射。

`TOPK=0` 表示不请求自动 LBR trampoline，可用于无间接调用优化的基线。


**图10 候选站点选择模块逻辑**

![alt text](./images/image-10.png)

**正数 TopK 的实际语义**：

1. 从 LBR 画像中保留至少一个 orig target 能解析到当前 moved target 的站点；
2. 只保留 `insn_len >= 5` 的长站点；
3. 按当前 `profile_weight` 热度顺序选择前 K 个；
4. 如果合格站点少于 K，只尝试全部合格站点；
5. 每站点最多载入 `rank=1`、`rank=2` 两个 target。

因此 TopK=1000 不是全部静态间接调用站点中的前1000，也不会自动包含短站点，它表示通过上述筛选条件后的待优化长站点集合的最大数目。

自动模式会固定为以下处理逻辑：

- long sites only；
- 最多两个 target；
- miss 保留 `orig_target`；
- 不回退全局哈希；
- 尽量将命中转换为条件直接 `je rel32 moved_target`。


## 八 核心实现：当前 long-site trampoline 语义

**图11 函数映射查询及跳板的快速转移**

![alt text](./images/image-11.png)

### 8.1 安装入口

长站点定义为原间接 call 指令长度 `insn_len >= 5`。安装时把原站点改为：

```asm
call rel32 trampoline
nop                         # 仅当原指令超过5字节
...
```

- 剩余原指令字节必须用 NOP 覆盖。目标函数 `ret` 先返回 `site+5`，再越过这些 NOP 到原指令末尾，保持调用/返回语义；

- 原站点到 trampoline 超过 ±2GB 时不能编码 `call rel32`，必须放弃安装并保持原指令不变。长站点不使用 short-site island；

- 当前 trampoline 默认以 `ENDBR64` 开头；设置 `XOBO_ICALL_OMIT_ENDBR=1`
才会省略。长站点从原 site 直接 call 进入时通常不依赖该指令，但源码仍为可能存在的间接入口保留它。任何删除实验都必须先核对 CET/IBT 与全部入口类型。

### 8.2 取得运行时 orig target
 
trampoline 使用 `r11` 保存真实目标：

- `call reg`：`mov r11, target_reg`；若本来就是 r11 则不生成 mov。
- `call [base+disp]`：把该内存值载入 r11。
- `call [base+index*scale+disp]`：按原寻址载入 r11。
- 依赖 rsp 的内存寻址会被拒绝，因为进入 trampoline 后栈指针已变化。

普通被调用函数 ABI 不要求保留 r11 和 EFLAGS；当前性能模式不保存 flags。

### 8.3 Top1/Top2 正常命中

若 orig target 可用 signed imm32 比较，且 moved target 相对实际 trampoline
分支末尾位于 ±2GB 内，最终逻辑为：

```asm
# Top1
cmp r11, orig1
je  rel32 moved1
jmp r11                     # miss → 原始目标
```

```asm
# Top2
cmp r11, orig1
je  rel32 moved1
cmp r11, orig2
je  rel32 moved2
jmp r11                     # 两次 miss → 原始目标
```

这是条件直接尾跳，不是项目普通直接调用站点优化，也是本项目应用间接调用优化的一个创新点。原站点仍通过
`call trampoline` 建立返回地址，目标函数 `ret` 的栈语义不变。

### 8.4 rel32 越界 fallback

trampoline 地址确定前先生成可独立执行的兼容槽：

```asm
cmp r11, orig
jne rel8 .next
mov r11, moved              # imm32或movabs imm64
jmp r11
.next:
```

确定地址后，可达目标把该槽原位改写为 `je rel32 moved`；多余空间填 NOP。不可达目标保留上面的 `jne rel8 + mov/jmp`。rel8 只跨越相邻的 10 或13字节命中块，位移固定处于安全范围。

### 8.5 不安装/安全跳过条件

- **典型原因** ：无 LBR target、target 不在当前 BOLT map、TopK 外、短站点、rsp-dependent、运行时字节与静态元数据不一致、调用类型不支持、寄存器编号非法、mmap失败、站点到 trampoline 超出 rel32、页面权限修改失败。

- 失败时不能留下半安装站点；原指令必须保持可执行。



## 九 重要数据文件

### 9.1 静态/BOLT 产物

- `xobo_data/indirect_call_sites_all.bin`：全部已识别间接调用站点元数据。
- `xobo_data/call_sites_all.bin`、`call_sites_list.bin`：调用站点数据。
- `xobo_data/perf.data`：BOLT cycles/LBR profile。
- `xobo_data/perf.fdata`：perf2bolt 输出。
- `xobo_data/server.bolted`：BOLT 优化二进制。
- `xobo_data/bolted_functions.bin`：待注入 moved 函数机器码。
- `xobo_data/bolted_func_map.bin`：original→moved 地址映射；reuse 必需。
- `xobo_data/code_intervals.bin`：代码区间信息。
- `xobo_data/unmoved_func.bin`、`vtable.bin`、`direct_call_sites_bolted.bin`：其他运行时替换数据；直接调用优化当前不在研究范围。

### 9.2 LBR/间接调用画像

- `xobo_data/lbr_icall_perf.data`：指定 mysqld PID 的专用间接分支 LBR 原始数据。
- `xobo_data/perf_script_sites.txt`：已匹配间接调用站点及采样权重，用于排序。
- `xobo_data/lbr_indirect_call_site_targets.txt`：当前自动 reuse 的 site→orig target
  输入，格式：

  ```text
  site=0x... orig=0x... hits=N rank=1
  ```

- `xobo_data/indirect_call_site_targets.txt`、`indirect_call_target_coverage.txt`、`indirect_call_site_summary.txt`、`indirect_call_backend_calls.txt`、
`indirect_call_profile_hits.txt`：旧 target profiling/coverage 实验产物，辅助项目进展的测试性文件，不能与当前专用 LBR 文件混为一谈。

### 9.3 运行与性能输出

- `xobo_data/mysqld.error.log`：MySQL 错误及 XOBO 注入/安装统计的主要证据。
- `xobo_data/debug.log`：替换库调试日志。
- `xobo_data/indirect_call_trampoline_map.bin`：成功安装的 site→trampoline 记录。
- `build/benchmark_output.txt`：当前运行的 benchmark stdout，会被覆盖；当前项目目录没有该类数据，已被统一整理到testA/B/C文件目录下。


## 十 Benchmark 规则

当前 benchmark 命令由 `config.json` 定义的，**核心条件**：

- 16 threads；
- 300 seconds；
- report interval 1 second；
- OLTP read-only；
- 相同 CPU/NUMA 绑定、数据库内容、MySQL 配置和机器负载。

**分析工具**

```bash
python3 scripts/analyze_sysbench.py build/benchmark_output.txt \
  --stable-start 11 --stable-end 290 --block 60
```

报告指标：sysbench 总体 TPS、逐秒均值、中位数、标准差/波动、稳定区间、平均延迟、P95、错误数。

**提升率计算方法**

```text
(optimized_tps - baseline_tps) / baseline_tps * 100%
```

每个版本至少重复3次，本实验采用交错执行 `A→B→A→B` 或轮换顺序，使用各轮总体TPS 的中位数比较，逐秒300个点高度相关，不能当作300次独立实验。


## 十一 当前实验结果

### 11.1 mysql workload：oltp_read_only.lua
#### 11.1.1 负载特征
```txt
读密集，避免大量写入、WAL 或 checkpoint 干扰；
查询模式重复，热点间接调用更容易稳定出现；
运行时间长，便于收集足够 LBR 样本；
查询执行器、索引和存储引擎路径中存在较多函数指针、虚函数和间接调用；
线程数和访问模式容易固定，适合做三轮 A/B 对照。
```

#### 11.1.2 bolt优化效力
```txt
reused BOLT artifacts: bolted_func_map entries=2029
summary pairs=529 sites=473 samples=244192935
```

#### 11.1.3 站点安装情况
```txt
202 个实际执行过的站点；
256 个不同的 site-target 对；
约 17.60 亿次间接调用；
171 个单态站点；
25 个双态站点；
6 个拥有两个以上 target 的多态站点；
Top1 覆盖约 94.00%；
Top2 覆盖约 99.88%
```

#### 11.1.4 结果
```txt
轮次TopK=0 TPSTopK=1000 TPS提升
19846.1710181.19+3.40%
29898.7810155.42+2.59%
39903.5610138.16+2.37%
```

### 11.2 postgres workload--只读
#### 11.2.1 负载特征
```txt
没有 WAL 和 checkpoint 干扰；
TPS 波动较小；
三轮结果容易比较；
适合判断优化是否稳定。
```
#### 11.2.2 bolt优化效力
```txt
bolted_func_map.bin count=1227 
summary pairs=166 sites=115 samples=232004191
```
#### 11.2.3 站点安装情况
```txt
indirect-call trampoline installed=21 (long: 15, short: 6), skipped=82
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3697 - indirect-call detail: installed_limit=unlimited
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3714 - indirect-call detail: total=2269 kind_reg=37 kind_mem=66 kind_other=0
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3718 - indirect-call profile detail: profiled_sites_total=115 profiled_sites_tried=103 profiled_sites_installed=21
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3722 - indirect-call detail: installed_mode_direct=15 installed_mode_small=6 installed_mode_fallback=0 installed_mode_aggressive5=0
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3727 - indirect-call detail: site_cache_enabled=1 lbr_reuse_mode=1 hot_inline_enabled=1 target_profiled_only=1 site_cache_topn=2 site_cache_sites_emitted=0 site_cache_targets_emitted=0 hot_inline_sites_emitted=103 hot_inline_targets_emitted=129 hot_inline_targets_skipped=0 direct_rel32_enabled=1 direct_rel32_sites_patched=21 direct_rel32_targets_patched=27 direct_rel32_targets_out_of_range=0
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3745 - indirect-call detail: skipped_target_reg_oob=0 skipped_mem_addring_unsupported=0 skipped_rsp_dependent=0 skipped_runtime_mismatch=0 skipped_mmap_failed=0 skipped_patch_rel32_far=0 skipped_patch_unsupported=0 skipped_patch_no_island=82 skipped_patch_other=0
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3758 - indirect-call detail: tramp_pool_total=1 tramp_pool_near=1
[XOBO][INFO] 2026-09-27 16:06:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:4408 - insert_machine_code() is done
```

#### 11.2.4 结果
```txt
PostgreSQL 静态间接调用站点共 2269 个。
三轮 LBR 画像合并后得到 98 个有权重站点。
其中发现 14 个稳定、可优化的长站点，包含 22 组 site-target 关系。
XOBO 最终成功安装 14/14 个长站点，短站点为 0。
生成 20 个 inline-cache 目标，20 个 direct-rel32 跳转全部成功，无越界和安装失败。
画像的 Top1 target 覆盖率约 68.45%，Top1+Top2 覆盖率约 92.36%。

XOBO 在 PostgreSQL 上的间接调用站点安装完全成功，当前只读负载下表现为约 0.5% 的小幅正收益。但由于收益小于约 1% 的跨轮波动，目前可以确认“没有明显性能回退，并存在正收益倾向”，还不能宣称获得了稳定、显著的性能提升。
```

#### 11.2.5 推测（造成该性能表现的最可能原因）
```txt
当前只读测试的优点是：
没有 WAL 和 checkpoint 干扰；
TPS 波动较小；
三轮结果容易比较；
适合判断优化是否稳定。

但它的缺点是：
主要执行简单的 SELECT；
业务路径较短；
可能只覆盖少数间接调用热点；
数据库管理和缓存开销占比较高；
当前只有 21 个站点最终安装，其中长站点 15 个、短站点 6 个。
```

### 11.3 postgres workload-写
#### 11.3.1 bolt优化效力
```txt
reused BOLT artifacts: bolted_func_map entries=1667
summary pairs=306 sites=199 samples=149709524
```
#### 11.3.2 站点安装情况
```txt
indirect-call trampoline installed=36 (long: 26, short: 10), skipped=142
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3697 - indirect-call detail: installed_limit=unlimited
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3714 - indirect-call detail: total=2269 kind_reg=54 kind_mem=124 kind_other=0
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3718 - indirect-call profile detail: profiled_sites_total=199 profiled_sites_tried=178 profiled_sites_installed=36
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3722 - indirect-call detail: installed_mode_direct=26 installed_mode_small=10 installed_mode_fallback=0 installed_mode_aggressive5=0
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3727 - indirect-call detail: site_cache_enabled=1 lbr_reuse_mode=1 hot_inline_enabled=1 target_profiled_only=1 site_cache_topn=2 site_cache_sites_emitted=0 site_cache_targets_emitted=0 hot_inline_sites_emitted=178 hot_inline_targets_emitted=230 hot_inline_targets_skipped=0 direct_rel32_enabled=1 direct_rel32_sites_patched=36 direct_rel32_targets_patched=44 direct_rel32_targets_out_of_range=0
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3745 - indirect-call detail: skipped_target_reg_oob=0 skipped_mem_addring_unsupported=0 skipped_rsp_dependent=0 skipped_runtime_mismatch=0 skipped_mmap_failed=0 skipped_patch_rel32_far=0 skipped_patch_unsupported=0 skipped_patch_no_island=142 skipped_patch_other=0
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3758 - indirect-call detail: tramp_pool_total=1 tramp_pool_near=1
[XOBO][INFO] 2026-09-27 18:50:08 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:4408 - insert_machine_code() is done
```

#### 11.3.3 结果
```txt
写入型 workload 中，topk1000 已经能够正常复用 BOLT 并完成注入，但现有两轮结果没有显示稳定的吞吐提升，甚至平均 TPS 略低于 topk0。
```

#### 11.3.4 推测
```txt
当前写入型 PostgreSQL 的主要瓶颈不在间接调用，而在 WAL、存储写入、并发资源或其他数据库管理开销，且测试期间的tps波动比较大。
```

### 11.4 Mongodb workload--只读
#### 11.4.1 bolt优化效力
```txt
bolted_func_map.bin count=4258 swiss_size=4258
summary pairs=1071 sites=764 samples=317431100
```
#### 11.4.2 站点安装情况
```txt
indirect-call trampoline installed=75 (long: 75, short: 0), skipped=378
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3697 - indirect-call detail: installed_limit=unlimited
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3714 - indirect-call detail: total=57938 kind_reg=98 kind_mem=355 kind_other=0
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3718 - indirect-call profile detail: profiled_sites_total=764 profiled_sites_tried=453 profiled_sites_installed=75
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3722 - indirect-call detail: installed_mode_direct=75 installed_mode_small=0 installed_mode_fallback=0 installed_mode_aggressive5=0
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3727 - indirect-call detail: site_cache_enabled=1 lbr_reuse_mode=1 hot_inline_enabled=1 target_profiled_only=1 site_cache_topn=2 site_cache_sites_emitted=0 site_cache_targets_emitted=0 hot_inline_sites_emitted=453 hot_inline_targets_emitted=477 hot_inline_targets_skipped=0 direct_rel32_enabled=1 direct_rel32_sites_patched=75 direct_rel32_targets_patched=76 direct_rel32_targets_out_of_range=0
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3745 - indirect-call detail: skipped_target_reg_oob=0 skipped_mem_addring_unsupported=0 skipped_rsp_dependent=0 skipped_runtime_mismatch=0 skipped_mmap_failed=0 skipped_patch_rel32_far=0 skipped_patch_unsupported=0 skipped_patch_no_island=378 skipped_patch_other=0
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3758 - indirect-call detail: tramp_pool_total=1 tramp_pool_near=1
[XOBO][INFO] 2026-09-30 16:21:46 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:4408 - insert_machine_code() is done
```

#### 11.4.3 统计到的profile热点分布状况
```txt
Top1  hits=17901021 share=9.04% cumulative=9.04%
Top2  hits=8697362 share=4.39% cumulative=13.44%
Top3  hits=3665150 share=1.85% cumulative=15.29%
Top4  hits=3480867 share=1.76% cumulative=17.05%
Top5  hits=2561885 share=1.29% cumulative=18.34%
Top6  hits=2287873 share=1.16% cumulative=19.50%
Top7  hits=1999665 share=1.01% cumulative=20.51%
Top8  hits=1920431 share=0.97% cumulative=21.48%
Top9  hits=1916138 share=0.97% cumulative=22.44%
Top10 hits=1914706 share=0.97% cumulative=23.41%
Top11 hits=1894133 share=0.96% cumulative=24.37%
Top12 hits=1642746 share=0.83% cumulative=25.20%
Top13 hits=1641239 share=0.83% cumulative=26.03%
Top14 hits=1637833 share=0.83% cumulative=26.85%
Top15 hits=1626013 share=0.82% cumulative=27.68%
Top16 hits=1619919 share=0.82% cumulative=28.49%
Top17 hits=1618466 share=0.82% cumulative=29.31%
Top18 hits=1534285 share=0.78% cumulative=30.09%
Top19 hits=1477648 share=0.75% cumulative=30.83%
Top20 hits=1466287 share=0.74% cumulative=31.57%
```

因此优化效果不明显甚至逆向，虽然选择了很多站点，但其中很多站点并不够热，不够集中（以运行期间的hits率作为衡量标准）:
```txt
少量站点优化收益 < trampoline、跳转、cache 判断和注入代码的额外开销
```

**当前最可能看到明显收益的组合**：
```txt
Workload C
+ 1M 内存数据集
+ YCSB 64 或 128 线程
+ mongod 0-15 / YCSB 16-31
+ PID-only LBR（没有实施，总是报terminate的错误）
+ TopK=8 或 16
```

#### 11.4.4 结果
```txt
// base
[OVERALL], Throughput(ops/sec), 258447.26246108516

// topk=0
OVERALL], Throughput(ops/sec), 266272.67212415335 
这里说明bolt确实是有优化的

// topk=1000
[OVERALL], Throughput(ops/sec), 261814.98986720707
额外安装的跳板范围不足以抵消带来的成本
```

#### 11.4.5 推测可能原因
```txt
TopK=1000 不是“优化越多越快”，它可能把更多站点引入了间接调用快速路径，但这些站点并不够热，最终额外的 trampoline/cache 判断开销超过了收益;
不再纠结该负载类型，间接调用的可优化空间有限
```

### 11.5 redis workload-GET
#### 11.5.1 bolt优化情况（轻量级）
```txt
count=114 swiss_size=114
summary pairs=14 sites=12 samples=13742484
```
#### 11.5.2 站点安装情况
```txt
trampoline installed=2 (long: 2, short: 0), skipped=8
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3697 - indirect-call detail: installed_limit=unlimited
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3714 - indirect-call detail: total=707 kind_reg=4 kind_mem=6 kind_other=0
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3718 - indirect-call profile detail: profiled_sites_total=12 profiled_sites_tried=10 profiled_sites_installed=2
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3722 - indirect-call detail: installed_mode_direct=2 installed_mode_small=0 installed_mode_fallback=0 installed_mode_aggressive5=0
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3727 - indirect-call detail: site_cache_enabled=1 lbr_reuse_mode=1 hot_inline_enabled=1 target_profiled_only=1 site_cache_topn=2 site_cache_sites_emitted=0 site_cache_targets_emitted=0 hot_inline_sites_emitted=10 hot_inline_targets_emitted=11 hot_inline_targets_skipped=0 direct_rel32_enabled=1 direct_rel32_sites_patched=2 direct_rel32_targets_patched=2 direct_rel32_targets_out_of_range=0
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3745 - indirect-call detail: skipped_target_reg_oob=0 skipped_mem_addring_unsupported=0 skipped_rsp_dependent=0 skipped_runtime_mismatch=0 skipped_mmap_failed=0 skipped_patch_rel32_far=0 skipped_patch_unsupported=0 skipped_patch_no_island=8 skipped_patch_other=0
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:3758 - indirect-call detail: tramp_pool_total=1 tramp_pool_near=1
[XOBO][INFO] 2026-09-30 20:04:54 /home/jxli/xobo-master/src/Instrumentation/ReplaceFunction.cpp:4408 - insert_machine_code() is done
```
#### 11.5.3 结果
```txt
在三组等时长配对实验中，topk1000 多安装两个站点后，平均吞吐提升约 0.31%，中位数吞吐提升约 0.80%，平均延迟下降约 1.07%。优化方向基本合理，但吞吐收益较小，且存在一轮回退，当前证据只能支持“有弱小的性能改善信号”，还不足以确认稳定的吞吐提升。
```

## 十二 项目成果总结
### 12.1 总体实现
本系统实现了一种基于静态优化结果的二进制程序间接函数调用在线重定向加速方法及系统，通过离线提取模块、静态重写模块、在线注入模块、候选站点选择模块以及在线重定向模块的协同工作，将静态阶段形成的优化函数版本进一步应用于运行时才能确定目标的间接函数调用路径。传统静态二进制优化方法主要面向直接调用路径进行优化，本发明通过建立原始函数与优化函数之间的映射关系，并结合运行时控制流重定向机制，使函数指针调用、回调函数调用以及动态分派等间接函数调用路径能够复用静态优化结果，从而扩大二进制优化覆盖范围，提高优化结果的实际利用效率。在一种具体应用验证中，本发明应用于 MySQL 8.0.40 数据库服务程序，在双路 Intel Xeon Gold 6326 处理器平台上，采用 sysbench 1.0.20 的 OLTP 只读负载进行性能测试。在相同静态重写结果的基础上，以未启用间接函数调用在线重定向机制的程序作为对照组，经三轮独立性能测试，分别计算两组在每轮测试稳定运行阶段的平均事务处理吞吐量（TPS），并基于两组的三轮测试结果计算相对提升率。统计结果表明，实验组相较于对照组的TPS提升约3%，验证了本发明在数据库服务程序中的性能优化效果。

### 12.2 多级跳转机制 
本项目针对间接函数调用站点可修改空间有限、调用位置与优化辅助代码之间可能存在较大地址距离的问题，提出了基于跳板代码区域和中继代码区域协同工作的分层控制流转接机制。该方式将调用站点有限的修改空间与较远距离的控制转移问题分层处理，从而扩大可实施在线重定向的站点范围。与此同时，中继代码区域的选择受到离线阶段形成的代码区域集合的约束，系统通过排除有效代码区间、正常后继执行区域以及已经分配的辅助区域，降低在线修改过程中覆盖原有有效代码或破坏正常执行路径的风险，提高运行时代码替换的安全性和可靠性。

### 12.3 快速函数地址查询机制 
本项目针对定位站点目标函数及其优化函数版本期间可能引入的较高开销的问题，设计了与跳板执行路径相适配的快速函数地址查询机制。系统利用静态重写阶段生成的原始函数位置与优化函数位置之间的对应关系，在目标进程内部构建适于快速访问的紧凑型地址映射结构，并通过降低映射结构装载率、利用函数地址特征进行散列处理以及限制冲突探测次数等方式，使函数版本查询能够在较少且可控的内存访问范围内完成。此外，本发明还引入了针对高频调用路径的快速判断机制，进一步减少了函数版本解析过程中的访问开销。

### 12.4 基于热度信息的选择安装策略
本项目能够结合程序行为信息对待重定向的间接函数调用站点进行优先级控制，使执行频率较高、预期优化收益较大的调用站点优先完成在线重定向，并可进一步综合考虑调用站点可修改空间、中继区域需求以及控制流路径复杂程度等因素调整处理顺序，从而避免对低频或收益有限的调用路径进行无差别修改。

### 12.5 分级诊断与优化反馈机制
本项目设置了分级诊断与优化反馈机制，通过获取在线重定向过程中各调用站点的实际安装情况和运行行为信息，为后续优化策略的调整提供依据。该机制能够利用站点安装结果、实际调用热度及目标函数分布等信息，辅助识别具有较高优化价值的调用路径，并为候选站点筛选、安装策略调整及内联缓存热点目标确定提供反馈信息，从而减少无效的站点安装与不必要的函数地址查询开销，提高在线重定向策略的针对性及优化资源的利用效率。


## 十三 当前研究方向与后续目标

### 13.1 当前项目的研究重点优先级

1. 只研究长站点间接调用优化；
2. 使用专用 LBR site-target 画像；
3. 每站点 Top1/Top2 inline cache；
4. 提升条件直接跳转覆盖率、减少动态分支和 trampoline 前端成本；
5. 用严格重复实验确认 TPS 收益。

### 13.2 有待优化实现的部分

- 短站点激进 2字节跳转/NOP island 优化：安装复杂且收益有限，已放弃作为
  当前主线；
- 项目普通直接调用站点优化：实验中不得顺带开启或修改；
- cache miss 全局哈希：当前 LBR long-site 模式明确回到 `orig_target`；
- 单纯扩大全局哈希容量：曾观察到冲突下降但 TPS 反而下降，不能假设容量越大
  性能越好；
- 旧 target-profiled trampoline：专用 LBR 文件已作为当前输入，不需要再先跑
  reuse 下的额外 target profiling。


## 十四 附录：AI辅助生成的测试类文件说明

- `tests/HotInlineEmitterTest.cpp`：Top1/Top2、jne rel8、je rel32、NOP填充、正负 rel32 边界和越界 fallback。
- `tests/LbrProfileTest.cpp`：LBR命令、branch stack解析、target排名。
- `tests/IcallLbrReuseModeTest.cpp`：reuse+TopK自动模式、缺失profile、long-only。
- `tests/IcallProfiledSiteSelectionTest.cpp`：画像站点筛选和TopK。
- `tests/FastMapCapacityTest.cpp`、`FastMapLayoutTest.cpp`：旧fast map机制。
- `tests/GuardedNopIslandTest.cpp`：短站点island实验。
- `tests/IcallTrampolineMapExclusionTest.cpp`：短站点多轮排除映射。

行为修改建议遵循：先写能因旧行为失败的聚焦测试，再做最小实现；构建相关target，运行聚焦测试，再运行完整 CTest 和 `git diff --check`。


## 十五 实验过程的认知误区以及解决办法

- `XOBO_REUSE_BOLT=1` 不是重新生成 BOLT；它依赖已有完整、相互匹配的产物；
- `TOPK=1000` 不保证安装1000个站点，只是合格 long sites 的上限；
- `hot_inline_enabled=1` 表示 emitter 路径已启用；是否真正变成 direct rel32还要看 patched/out-of-range 计数；
- LBR hits、`perf_script_sites.txt` 权重、旧 runtime target-profile hits 是不同数据源，不能直接混排而不说明口径；
- “安装成功”不等于“有性能收益”；低热度站点、低coverage、前端膨胀和分支预测变化都可能抵消收益；
- 更大哈希表可能增加 cache/TLB 工作集，降低冲突不保证提升 TPS；
- benchmark 文件名可能被手工改名；先核对命令、时间戳、日志模式和内容；
- MySQL `[InnoDB] InnoDB initialization has ended.` 表示初始化完成，不是报错；
- 不要用一次逐秒曲线的波动直接证明间接分支预测问题；需要 PMU 数据或重复
  对照实验。

