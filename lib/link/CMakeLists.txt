# SPDX-License-Identifier: MIT
include("${PROJECT_SOURCE_DIR}/cmake/CmBoost.cmake") # Asio
find_package(OpenSSL 3 REQUIRED GLOBAL)
find_package(Threads REQUIRED)

add_library(cm_link STATIC src/Authority.cpp src/Connection.cpp src/Frame.cpp src/Invitation.cpp src/KeyFile.cpp src/Keys.cpp
    src/PrivateFiles.cpp src/Reconnector.cpp src/Strings.cpp src/Tls.cpp)
add_library(cm::link ALIAS cm_link)
target_include_directories(cm_link PUBLIC include)
target_compile_features(cm_link PUBLIC cxx_std_20)
target_link_libraries(cm_link PUBLIC cm::bytes cm::net cm::boost OpenSSL::SSL OpenSSL::Crypto Threads::Threads PRIVATE cm_warnings)

# For the tests of the programs too: a proxy that cuts, freezes and slows; ports reserved per test process.
add_library(cm_link_testing STATIC EXCLUDE_FROM_ALL testing/src/FaultProxy.cpp testing/src/Ports.cpp)
add_library(cm::link_testing ALIAS cm_link_testing)
target_include_directories(cm_link_testing PUBLIC testing/include)
target_compile_features(cm_link_testing PUBLIC cxx_std_20)
target_link_libraries(cm_link_testing PUBLIC cm::boost cm::net Threads::Threads PRIVATE cm_warnings)

cm_add_test(cm_link_tests
    SOURCES tests/Main.cpp tests/ConnectionTests.cpp tests/FrameTests.cpp tests/KeyTests.cpp tests/MessageTests.cpp
            tests/TextTests.cpp tests/TlsTests.cpp tests/VersionTests.cpp
    LIBS cm::link)
if(TARGET cm_link_tests)
    target_compile_definitions(cm_link_tests PRIVATE CM_LINK_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
endif()
cm_add_test(cm_link_fault_tests SOURCES tests/FaultTests.cpp tests/PortsTests.cpp LIBS cm::link cm::link_testing)

cm_add_fuzzer(cm_link_fuzz_frames SOURCES fuzz/FuzzFrames.cpp LIBS cm::link)
cm_add_fuzzer(cm_link_fuzz_messages SOURCES fuzz/FuzzMessages.cpp LIBS cm::link)
