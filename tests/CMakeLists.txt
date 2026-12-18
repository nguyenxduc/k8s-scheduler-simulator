add_executable(ksim_tests
  test_types.cpp
  test_cluster_state.cpp
  test_event_queue.cpp
  test_scheduling_queue.cpp
  test_filters.cpp
  test_scores.cpp
  test_node_search.cpp
  test_config.cpp
  test_trace.cpp
  test_generator.cpp
  test_metrics.cpp
  test_scheduler.cpp
  test_simulator.cpp
)
target_link_libraries(ksim_tests PRIVATE ksim_core GTest::gtest_main)
target_compile_definitions(ksim_tests PRIVATE KSIM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
ksim_set_warnings(ksim_tests)

include(GoogleTest)
gtest_discover_tests(ksim_tests DISCOVERY_TIMEOUT 60)
