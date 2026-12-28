if(BUILD_TESTING)
    set(drawRunEnvironment "ANYPS5_NO_SHADER_CACHE=1;APS5_DRAW_PIPELINE=1;APS5_PIPELINED_DRAWS=32;APS5_PIPELINE_DISPATCH=1;APS5_NO_BASE_VERTEX_BUILTIN=1;APS5_DRAW_CACHE_INDIRECT=1;APS5_DRAW_CACHE_PUSH_WORD=1")
    add_test(NAME agc_driver_draw_indirect_run_formed COMMAND agc_driver_draw_indirect_run_tests --require-runs)
    set_tests_properties(agc_driver_draw_indirect_run_formed PROPERTIES ENVIRONMENT "${drawRunEnvironment}" SKIP_RETURN_CODE 77 TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_draw_indirect_run_disabled COMMAND agc_driver_draw_indirect_run_tests --forbid-runs)
    set_tests_properties(agc_driver_draw_indirect_run_disabled PROPERTIES ENVIRONMENT "${drawRunEnvironment};APS5_NO_DRAW_RUNS=1" SKIP_RETURN_CODE 77 TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_draw_indirect_run_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    add_test(NAME agc_driver_draw_indirect_run_lowered_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -DLOWERED=ON
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    add_test(NAME agc_driver_draw_indirect_run_lowered_completion_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -DLOWERED=ON
            -DCOMPLETION=ON
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    add_test(NAME agc_driver_draw_indirect_run_accumulate_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -DLOWERED=ON
            -DACCUMULATE=ON
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    add_test(NAME agc_driver_draw_indirect_run_feedback_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -DFEEDBACK=ON
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    add_test(NAME agc_driver_draw_indirect_run_data_hit_pixels COMMAND ${CMAKE_COMMAND}
            -DFIXTURE=$<TARGET_FILE:agc_driver_draw_indirect_run_tests>
            -DWORKING_DIRECTORY=${CMAKE_SOURCE_DIR}
            -DLOWERED=ON
            -DDATA_HIT=ON
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/DrawIndirectRunCompare.cmake)
    string(REPLACE ";APS5_NO_BASE_VERTEX_BUILTIN=1" "" loweredRunEnvironment "${drawRunEnvironment}")
    add_test(NAME agc_driver_draw_indirect_run_data_hit_opt_out COMMAND agc_driver_draw_indirect_run_tests --forbid-runs --lowered --data-hit)
    set_tests_properties(agc_driver_draw_indirect_run_data_hit_opt_out PROPERTIES ENVIRONMENT "${loweredRunEnvironment};APS5_NO_PATCHED_DRAW_RUNS=1" SKIP_RETURN_CODE 77 TIMEOUT 120 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(agc_driver_draw_indirect_run_data_hit_pixels agc_driver_draw_indirect_run_accumulate_pixels agc_driver_draw_indirect_run_feedback_pixels agc_driver_draw_indirect_run_pixels agc_driver_draw_indirect_run_lowered_pixels agc_driver_draw_indirect_run_lowered_completion_pixels PROPERTIES TIMEOUT 300 SKIP_REGULAR_EXPRESSION "draw indirect run comparison: skipped")
    if(WIN32)
        set_tests_properties(agc_driver_draw_indirect_run_formed agc_driver_draw_indirect_run_disabled agc_driver_draw_indirect_run_data_hit_pixels agc_driver_draw_indirect_run_data_hit_opt_out agc_driver_draw_indirect_run_accumulate_pixels agc_driver_draw_indirect_run_feedback_pixels agc_driver_draw_indirect_run_pixels agc_driver_draw_indirect_run_lowered_pixels agc_driver_draw_indirect_run_lowered_completion_pixels PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
