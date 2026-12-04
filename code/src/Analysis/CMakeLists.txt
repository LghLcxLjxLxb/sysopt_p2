add_library(Benchmark SHARED 
            Benchmark.cpp)

target_link_libraries(Benchmark PRIVATE 
            CommandPattern
            Boost::serialization)

add_library(ExtractMachineCode SHARED 
            ExtractMachineCode.cpp)

find_package(Boost REQUIRED COMPONENTS serialization)

if(Boost_FOUND)
    include_directories(${Boost_INCLUDE_DIRS})
    target_link_libraries(ExtractMachineCode ${Boost_LIBRARIES})
endif()
