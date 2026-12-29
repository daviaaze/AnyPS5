add_test_executable(agc_gpu_clock_tests
        tests/GpuClock.cpp
        Execution/src/GpuClock.cpp
)
target_include_directories(agc_gpu_clock_tests PRIVATE ${LIBS_INCLUDE_DIR})
set_target_properties(agc_gpu_clock_tests PROPERTIES CXX_EXTENSIONS OFF)
configure_windows_unwind(agc_gpu_clock_tests)
add_test(NAME agc_gpu_clock COMMAND agc_gpu_clock_tests)
