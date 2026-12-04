# config.json
This is a detailed description of _config.json_.

## Parameters
### binaries
- perf: the path to perf.
- nm: the path to nm.
- objdump: the path to objdump.
- numactl: the path to numactl.
- taskset: the path to taskset.
- perf2bolt: the path to perf2bolt which support for `enable-xobo`.
- llvm-bolt: the path to llvm-bolt which support for `enable-xobo`.
- server: the path to server binary.(eg. mysqld or mongod)

### directories
- tmp_data_dir: the path where temporary files are stored.
- lib: the path to your libReplacement.so.'s lib.(eg `path/to/build/lib`)

### commands
- server_cmd: the command to start up server like mysqld or mongod.
- init_benchmark_cmd: the command to initialize benchmark.
- run_benchmark_cmd: tht command to run benchmark.

### generals
- perf_profile_time: Perf sampling time.
- LBR: Set to "true" if LBR(Last Branch Record) is present, "false" otherwise.
- BOLT_Param: llvm-bolt parameters list, Each argument is separated by a comma.(note: --hybrid-guess is added by default, You have to choose one of "--hotness-guess", "--iterative-guess", "--hybrid-guess".)
- bind_numa: numactl parameters list, Each argument is separated by a comma.(eg. "--cpunodebind=0" or "--cpunodebind=0,1")
- bind_core: Specifies the CPU to bind to.(eg. "0,1" or "0-15" or "0-15,32-47")




