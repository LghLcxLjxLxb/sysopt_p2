add_executable(Tracer
    Tracer.cpp
)

target_link_libraries(Tracer PRIVATE 
    ExtractMachineCode PtracePause Benchmark Runtime Networking Utils Infrastructure WriteFile elf)

add_executable(ExtractCallSites
    ExtractCallSites.cpp
)

target_link_libraries(ExtractCallSites PRIVATE 
    Runtime Utils CommandPattern)


add_executable(ExtractIndirectCallSites
    ExtractIndirectCallSites.cpp
)

target_link_libraries(ExtractIndirectCallSites PRIVATE
    Runtime Utils CommandPattern
    Boost::serialization
)

add_executable(ExtractIndirectSiteWeights
    ExtractIndirectSiteWeights.cpp
)

target_link_libraries(ExtractIndirectSiteWeights PRIVATE
    Benchmark Runtime Utils
)

find_library(UNWIND_X86_64_LIBRARY NAMES unwind-x86_64)
if(UNWIND_X86_64_LIBRARY)
    target_link_libraries(Tracer PRIVATE ${UNWIND_X86_64_LIBRARY})
    target_link_libraries(ExtractCallSites PRIVATE ${UNWIND_X86_64_LIBRARY})
else()
    message(FATAL_ERROR "libunwind-x86_64 library not found.")
endif()

find_package(Boost REQUIRED COMPONENTS serialization)

if(Boost_FOUND)
    include_directories(${Boost_INCLUDE_DIRS})
    target_link_libraries(ExtractCallSites PRIVATE ${Boost_LIBRARIES})
endif()
