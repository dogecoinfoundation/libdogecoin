execute_process(
    COMMAND "${SUCH_EXE}" -c raccoong_v2_build_commit_tx
    RESULT_VARIABLE result
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr)

if(result EQUAL 0)
    message(FATAL_ERROR "v2 commit builder accepted a request with missing arguments")
endif()

set(output "${stdout}${stderr}")
if(NOT output MATCHES "v2 builders require -x, -s, -k, -m, -p, -i")
    message(FATAL_ERROR "v2 commit builder did not reach its argument validation: ${output}")
endif()
