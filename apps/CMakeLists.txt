add_library(ksim_cli STATIC ksim/cli.cpp)
target_include_directories(ksim_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/ksim)
target_link_libraries(ksim_cli PUBLIC ksim_core)
ksim_set_warnings(ksim_cli)

add_executable(ksim ksim/main.cpp)
target_link_libraries(ksim PRIVATE ksim_cli)
ksim_set_warnings(ksim)
