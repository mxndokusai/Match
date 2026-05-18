add_executable(unit_tests
    unit_tests.cpp
)
target_link_libraries(unit_tests
    PRIVATE
    orderbook
    GTest::gtest_main
)

add_executable(coro_tests
  coro_tests.cpp
)
target_link_libraries(coro_tests
  PRIVATE
  orderbook
  GTest::gtest_main
)

add_executable(codec_tests
  codec_tests.cpp
)
target_link_libraries(codec_tests
  PRIVATE
  orderbook
  GTest::gtest_main
)

add_executable(gateway_tests
  gateway_tests.cpp
)
target_link_libraries(gateway_tests
  PRIVATE
  orderbook
  GTest::gtest_main
)

add_executable(limit_tests
  limit_tests.cpp
)
target_link_libraries(limit_tests
  PRIVATE
  orderbook
  GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(unit_tests)
add_test(NAME unit_tests COMMAND unit_tests)
add_test(NAME coro_tests COMMAND coro_tests)
add_test(NAME codec_tests COMMAND codec_tests)
add_test(NAME gateway_tests COMMAND gateway_tests)
add_test(NAME limit_tests COMMAND limit_tests)
