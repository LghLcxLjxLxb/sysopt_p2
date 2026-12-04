add_executable(BoltInstrumentor
    BoltInstrumentor.cpp
)

target_link_libraries(BoltInstrumentor PRIVATE
    Runtime
    Utils
    CommandPattern
    Boost::serialization
    pthread
    dl
)

find_package(Boost REQUIRED COMPONENTS serialization)

if(Boost_FOUND)
    include_directories(${Boost_INCLUDE_DIRS})
    target_link_libraries(BoltInstrumentor PRIVATE ${Boost_LIBRARIES})
endif()