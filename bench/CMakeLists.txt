add_executable(ksim_bench
  bench_search.cpp
  bench_preemption.cpp
  bench_packing.cpp
  bench_scheduler.cpp
  bench_playground.cpp
)
target_link_libraries(ksim_bench PRIVATE ksim_core benchmark::benchmark_main)
ksim_set_warnings(ksim_bench)

add_executable(ksim_throughput throughput.cpp)
target_link_libraries(ksim_throughput PRIVATE ksim_core)
ksim_set_warnings(ksim_throughput)
