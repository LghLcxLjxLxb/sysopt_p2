# XOBO: An X86-64 Online Binary Optimizer
[Ocolos](https://github.com/upenn-acg/ocolos-public) is the first _online_ code layout optimization system on the Intel64 platform for unmodified applications.  Building upon the OCOLOS framework, we develop the XOBO by redesigning crucial modules to support X86-64 instruction set architecture.

# Prerequisites
Please refer instructions from links or directly run commands listed below to install prerequisites: 
- Linux Perf:`sudo apt-get install linux-tools-common linux-tools-generic` 
- libunwind: [https://github.com/libunwind/libunwind](https://github.com/libunwind/libunwind) (1.7+ version)
- binutils (for objdump) [^1] : [https://ftp.gnu.org/gnu/binutils/](https://ftp.gnu.org/gnu/binutils/) 
- boost: `sudo apt-get install libboost-all-dev` 

## Download XOBO
``` bash
> git clone git@github.com:lyf-g/xobo.git
```

## Install BOLT
To use `llvm-bolt` and `perf2bolt` utilities, `BOLT` needs to be installed. \
Please follow the commands below to install `BOLT` \
We adapted BOLT to XOBO.
```bash
> git clone git@github.com:lyf-g/llvm.git
> cd llvm
> mkdir build && cd build
> cmake -G "Unix Makefiles" ../llvm -DLLVM_TARGETS_TO_BUILD="X86;AArch64" -DLLVM_ENABLE_ZLIB=ON -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_ASSERTIONS=ON -DLLVM_ENABLE_PROJECTS="clang;lld;bolt" 
> make 
```

### Build workloads

#### Build MySQL from source
Please refer to [`docs/workloads/mysql.md`](docs/workloads/mysql.md) for details.

## Build & Run XOBO
- Navigate to `xobo` directory.
- Fill out the configuration file( _config.json_ ),see [`docs/config.md`](docs/config.md) for detail..
- Then run the following commands:
```
> mkdir build && cd build
> cmake .. 
> make
> ./bin/ExtractCallSites
> ./bin/ExtractIndirectCallSites
> ./bin/ExtractIndirectSiteWeights
> ./bin/Tracer
```
- `make` will produce 3 executables (`Tracer` & `ExtractCallSites` & `ExtractIndirectCallSites` & `ExtractIndirectSiteWeights`)+ 1 shared library (`libReplacement.so`). 
   * If libunwind library is stored in other places instead of `/usr/local/lib`, you also need to edit CMakelists.txt and update it to the corresponding path.
   * If libunwind's header files are stored in other places instead of `/usr/local/include`, you also need to edit CMakelists.txt and update it to the corresponding path. 
- `./ExtractCallSites` will produce 2 files which store all call sites information extracted from the target binary (a.k.a. `mysqld`) to the `tmp_data_dir` you specified in the config file. 
- `./Tracer` will invoke both server process(a.k.a. `mysqld`) and benchmark workloads(a.k.a. `sysbench`), and then perform code layout optimization during runtime. 
   * The output of benchmark's throughput can be found in `build/benchmark_output.txt`.
   * After one run , if you want to start another run, please first shutdown the current server process. 
- `./ExtractIndirectCallSites` will produce 4 files which store all indirect call sites information extracted from the target binary (a.k.a. `mysqld`) to the `tmp_data_dir` you specified in the config file. 
- `ExtractIndirectSiteWeights` will produce 3files which store all indirect call sites information and target profiles extracted from the target binary (a.k.a. `mysqld`) to the `tmp_data_dir` you specified in the config file. 

## code/src/
源码文件：核心实现。其中，不同模块的功能会在打包作业根目录下的report.md中详细说明。

### 1 code/src/Analysis
前期数据准备阶段
### 2 code/src/Core
各个进程通信组件
### 3 code/src/Driver
tracer主流程启动入口
### 4 code/src/Instrumentation
在线注入模块

## code/config.json
该文件设置项目运行时的所有配置

## code/docs/
### 1. xobo_gudie.md
对本项目基于的原有项目xobo框架的介绍
### 2. config.md
对前面config.json各个字段的解释说明
### 3. workloads/mysql.md
介绍以mysql作为负载的实验信息等环境配置

## code/xobo_data
项目运行过程中的中间数据文件存储位置

## code/scripts
测试结果的数据分析脚本

## code/tests
Ai辅助生成的测试文件