add_executable(FastMapCapacityTest
    FastMapCapacityTest.cpp
)

add_test(NAME FastMapCapacityTest COMMAND FastMapCapacityTest)

add_executable(FastMapLayoutTest
    FastMapLayoutTest.cpp
)

add_test(NAME FastMapLayoutTest COMMAND FastMapLayoutTest)

add_executable(HotInlineEmitterTest
    HotInlineEmitterTest.cpp
)

add_test(NAME HotInlineEmitterTest COMMAND HotInlineEmitterTest)

add_executable(IcallProfiledSiteSelectionTest
    IcallProfiledSiteSelectionTest.cpp
)

add_test(NAME IcallProfiledSiteSelectionTest COMMAND IcallProfiledSiteSelectionTest)

add_executable(GuardedNopIslandTest
    GuardedNopIslandTest.cpp
)

add_test(NAME GuardedNopIslandTest COMMAND GuardedNopIslandTest)

add_executable(IcallTrampolineMapExclusionTest
    IcallTrampolineMapExclusionTest.cpp
)

add_test(NAME IcallTrampolineMapExclusionTest COMMAND IcallTrampolineMapExclusionTest)

add_executable(LbrProfileTest
    LbrProfileTest.cpp
)

add_test(NAME LbrProfileTest COMMAND LbrProfileTest)

add_executable(IcallLbrReuseModeTest
    IcallLbrReuseModeTest.cpp
)

add_test(NAME IcallLbrReuseModeTest COMMAND IcallLbrReuseModeTest)

add_executable(ConfigPathTest
    ConfigPathTest.cpp
)

add_test(NAME ConfigPathTest COMMAND ConfigPathTest)

add_executable(WorkloadPathsTest
    WorkloadPathsTest.cpp
)

add_test(NAME WorkloadPathsTest COMMAND WorkloadPathsTest)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(
    NAME WorkloadPythonTests
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_CURRENT_SOURCE_DIR}/python
            -p test_*.py
            -v
)
set_tests_properties(WorkloadPythonTests PROPERTIES
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
)
