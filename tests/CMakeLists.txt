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
  test_cli.cpp
  test_preemption.cpp
  test_packing.cpp
  test_thread_pool.cpp
  test_task_pool.cpp
  test_framework.cpp
  test_node_affinity.cpp
  test_gpu.cpp
  test_telemetry.cpp
  test_live_scheduler.cpp
  test_autoscaler.cpp
  test_explain.cpp
  test_kube_mapping.cpp
  test_playground.cpp
  test_playground_live.cpp
  test_kube_sync.cpp
  test_jobs.cpp
  test_server.cpp
)
target_link_libraries(ksim_tests PRIVATE ksim_core ksim_cli ksim_httplib GTest::gtest_main)
target_compile_definitions(ksim_tests PRIVATE KSIM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
ksim_set_warnings(ksim_tests)

include(GoogleTest)
gtest_discover_tests(ksim_tests DISCOVERY_TIMEOUT 60)

# The real binary must exit non-zero on a malformed trace.
add_test(NAME cli_bad_trace
  COMMAND ksim run
    --cluster ${PROJECT_SOURCE_DIR}/examples/cluster.json
    --trace ${PROJECT_SOURCE_DIR}/tests/data/bad-trace.csv
    --strategy ${PROJECT_SOURCE_DIR}/examples/strategy-default.json)
set_tests_properties(cli_bad_trace PROPERTIES WILL_FAIL TRUE)
