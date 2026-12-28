if(NOT DEFINED FIXTURE)
    message(FATAL_ERROR "Missing FIXTURE")
endif()
set(runEnvironment "ANYPS5_NO_SHADER_CACHE=1" "APS5_DRAW_PIPELINE=1" "APS5_PIPELINED_DRAWS=32" "APS5_PIPELINE_DISPATCH=1" "APS5_DRAW_CACHE_INDIRECT=1" "APS5_DRAW_CACHE_PUSH_WORD=1")
if(LOWERED)
    list(PREPEND runEnvironment "--unset=APS5_NO_BASE_VERTEX_BUILTIN")
    set(fixtureArgs --lowered)
    if(COMPLETION)
        list(APPEND fixtureArgs --completion)
    endif()
else()
    list(APPEND runEnvironment "APS5_NO_BASE_VERTEX_BUILTIN=1")
endif()
execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env --unset=APS5_NO_DRAW_RUNS ${runEnvironment} "${FIXTURE}" --require-runs ${fixtureArgs}
        WORKING_DIRECTORY "${WORKING_DIRECTORY}"
        RESULT_VARIABLE enabledResult OUTPUT_VARIABLE enabledOutput ERROR_VARIABLE enabledError TIMEOUT 120
)
if(enabledResult STREQUAL "77")
    message(STATUS "draw indirect run comparison: skipped, required Vulkan support is unavailable")
    return()
endif()
if(NOT enabledResult STREQUAL "0" OR NOT enabledOutput MATCHES "pixels=([0-9a-f]+) runs=([0-9]+)")
    message(FATAL_ERROR "The fixture with draw runs failed: ${enabledResult}\n${enabledOutput}\n${enabledError}")
endif()
set(enabledPixels "${CMAKE_MATCH_1}")
set(enabledRuns "${CMAKE_MATCH_2}")
execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env ${runEnvironment} "APS5_NO_DRAW_RUNS=1" "${FIXTURE}" --forbid-runs ${fixtureArgs}
        WORKING_DIRECTORY "${WORKING_DIRECTORY}"
        RESULT_VARIABLE disabledResult OUTPUT_VARIABLE disabledOutput ERROR_VARIABLE disabledError TIMEOUT 120
)
if(NOT disabledResult STREQUAL "0" OR NOT disabledOutput MATCHES "pixels=([0-9a-f]+) runs=([0-9]+)")
    message(FATAL_ERROR "The fixture without draw runs failed: ${disabledResult}\n${disabledOutput}\n${disabledError}")
endif()
set(disabledPixels "${CMAKE_MATCH_1}")
if(NOT enabledPixels STREQUAL disabledPixels)
    message(FATAL_ERROR "Draw runs changed the pixels: ${enabledPixels} with runs (${enabledRuns} formed), ${disabledPixels} without")
endif()
message(STATUS "draw indirect run comparison: identical pixels ${enabledPixels}, ${enabledRuns} runs formed")
