include(GoogleTest)

add_executable(udp_test TestUdp.cpp)
target_link_libraries(udp_test PRIVATE great-hole-core-asan GTest::gtest_main)
target_compile_options(udp_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(udp_test PRIVATE -fsanitize=address)
gtest_discover_tests(udp_test)

add_executable(udp_mux_test TestUdpMux.cpp)
target_link_libraries(udp_mux_test PRIVATE great-hole-core-asan GTest::gtest_main)
target_compile_options(udp_mux_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(udp_mux_test PRIVATE -fsanitize=address)
gtest_discover_tests(udp_mux_test)

add_executable(udp_dyn_mux_test TestUdpDynMux.cpp)
target_link_libraries(udp_dyn_mux_test PRIVATE great-hole-core-asan GTest::gtest_main)
target_compile_options(udp_dyn_mux_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(udp_dyn_mux_test PRIVATE -fsanitize=address)
gtest_discover_tests(udp_dyn_mux_test)

add_executable(lcrq_test TestLcrq.cpp)
target_link_libraries(lcrq_test PRIVATE great-hole-core-asan lcrq GTest::gtest_main)
target_compile_options(lcrq_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(lcrq_test PRIVATE -fsanitize=address)
gtest_discover_tests(lcrq_test)

add_executable(rs_test TestRs.cpp)
target_link_libraries(rs_test PRIVATE great-hole-core-asan GTest::gtest_main)

target_compile_options(rs_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(rs_test PRIVATE -fsanitize=address)
gtest_discover_tests(rs_test)

add_executable(tcp_pool_test TestTcpPool.cpp)
target_link_libraries(tcp_pool_test PRIVATE great-hole-core-asan GTest::gtest_main)
target_compile_options(tcp_pool_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(tcp_pool_test PRIVATE -fsanitize=address)
gtest_discover_tests(tcp_pool_test)

add_executable(fake_tcp_test TestFakeTcp.cpp)
target_link_libraries(fake_tcp_test PRIVATE great-hole-core-asan GTest::gtest_main)
target_compile_options(fake_tcp_test PRIVATE -fsanitize=address -fno-omit-frame-pointer)
target_link_options(fake_tcp_test PRIVATE -fsanitize=address)
gtest_discover_tests(fake_tcp_test)
