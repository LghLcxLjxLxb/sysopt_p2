add_library(Runtime SHARED
    Runtime.cpp
)
target_include_directories(Runtime PUBLIC
    ${THIRD_PARTY_DIR}/nlohmann
)

add_library(Networking SHARED
    Communication.cpp
)

add_library(Infrastructure SHARED
    Infrastructure.cpp
)

target_link_libraries(Infrastructure PRIVATE 
    ExtractMachineCode)

add_library(WriteFile SHARED
    WriteFiles.cpp)

target_link_libraries(WriteFile PRIVATE elf)
