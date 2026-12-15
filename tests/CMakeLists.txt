find_package(GTest REQUIRED)

add_executable(SocketStressTest SocketStressTest.cpp)
target_link_libraries(SocketStressTest PRIVATE Arcus GTest::gtest GTest::gtest_main protobuf::libprotobuf boost::boost)
if (WIN32)
    target_compile_definitions(SocketStressTest PRIVATE -D_WIN32_WINNT=0x0601)
    target_link_libraries(SocketStressTest PRIVATE Ws2_32 Mswsock)

    # There is no RPATH on Windows, so the library has to be next to the executable to be found
    add_custom_command(TARGET SocketStressTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:Arcus> $<TARGET_FILE_DIR:SocketStressTest>)
endif ()

# The tests use real sockets and threads, so a hang must not block the whole run
add_test(NAME SocketStressTest COMMAND SocketStressTest WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(SocketStressTest PROPERTIES TIMEOUT 600)
