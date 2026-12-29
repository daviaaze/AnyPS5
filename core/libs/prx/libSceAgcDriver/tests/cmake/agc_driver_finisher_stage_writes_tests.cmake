if(BUILD_TESTING)
    agc_add_draw_pipeline_test(agc_driver_finisher_stage_writes)
    add_test(NAME agc_driver_finisher_stage_writes_undeclared COMMAND agc_driver_finisher_stage_writes_tests)
    set_tests_properties(agc_driver_finisher_stage_writes_undeclared PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_DRAW_PIPELINE=1;APS5_PIPELINED_DRAWS=32;APS5_PIPELINE_DISPATCH=1;APS5_NO_HELD_STAGE_WRITES=1"
            TIMEOUT 60 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_finisher_stage_writes_undeclared PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
