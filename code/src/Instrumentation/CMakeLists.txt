add_library(Replacement SHARED
    ReplaceFunction.cpp
)

find_package(Boost REQUIRED COMPONENTS serialization)
find_package(absl REQUIRED)

target_link_libraries(Replacement
    PRIVATE
    dl
    Boost::serialization
    absl::flat_hash_map
)

# 让共享库在链接阶段就暴露未定义符号，避免拖到运行时才炸
target_link_options(Replacement PRIVATE "-Wl,--no-undefined")

add_library(PtracePause SHARED
    PtracePause.cpp
)

target_link_libraries(PtracePause
    PRIVATE
    unwind-ptrace
    unwind
)