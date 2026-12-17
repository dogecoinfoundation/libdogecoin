execute_process(
    COMMAND "${SUCH_EXE}" -c dilithium2_keygen
    RESULT_VARIABLE keygen_result
    OUTPUT_VARIABLE key_output
    ERROR_VARIABLE key_error)
if(NOT keygen_result EQUAL 0)
    message(FATAL_ERROR "ML-DSA-44 CLI key generation failed")
endif()

string(REGEX MATCH "public key:[ \t]*([0-9A-Fa-f]+)" _ "${key_output}")
set(public_key "${CMAKE_MATCH_1}")
string(REGEX MATCH "secret key:[ \t]*([0-9A-Fa-f]+)" _ "${key_output}")
set(secret_key "${CMAKE_MATCH_1}")
if(NOT public_key OR NOT secret_key)
    message(FATAL_ERROR "ML-DSA-44 CLI key generation output was incomplete")
endif()

execute_process(
    COMMAND "${SUCH_EXE}" -c mldsa44_sign -p "${secret_key}" -x 00
    RESULT_VARIABLE sign_result
    OUTPUT_VARIABLE sign_output
    ERROR_VARIABLE sign_error)
if(NOT sign_result EQUAL 0)
    message(FATAL_ERROR "Phase 1 ML-DSA-44 CLI signing failed")
endif()

string(REGEX MATCH "signature:[ \t]*([0-9A-Fa-f]+)" _ "${sign_output}")
set(signature "${CMAKE_MATCH_1}")
if(NOT signature)
    message(FATAL_ERROR "Phase 1 ML-DSA-44 CLI signature output was incomplete")
endif()

execute_process(
    COMMAND "${SUCH_EXE}" -c mldsa44_verify -k "${public_key}" -x 00 -s "${signature}"
    RESULT_VARIABLE verify_result
    OUTPUT_VARIABLE verify_output
    ERROR_VARIABLE verify_error)
if(NOT verify_result EQUAL 0 OR NOT verify_output MATCHES "VERIFIED")
    message(FATAL_ERROR "Phase 1 ML-DSA-44 CLI verification failed")
endif()

execute_process(
    COMMAND "${SUCH_EXE}" -c dilithium2_sign -p "${secret_key}" -x 00
    RESULT_VARIABLE legacy_sign_result
    OUTPUT_VARIABLE legacy_sign_output)
if(NOT legacy_sign_result EQUAL 0)
    message(FATAL_ERROR "Legacy DIL2 CLI signing failed")
endif()
string(REGEX MATCH "signature:[ \t]*([0-9A-Fa-f]+)" _ "${legacy_sign_output}")
set(legacy_signature "${CMAKE_MATCH_1}")
if(NOT legacy_signature)
    message(FATAL_ERROR "Legacy DIL2 CLI signature output was incomplete")
endif()
execute_process(
    COMMAND "${SUCH_EXE}" -c dilithium2_verify -k "${public_key}" -x 00 -s "${legacy_signature}"
    RESULT_VARIABLE legacy_verify_result
    OUTPUT_VARIABLE legacy_verify_output)
if(NOT legacy_verify_result EQUAL 0 OR NOT legacy_verify_output MATCHES "VERIFIED")
    message(FATAL_ERROR "Legacy DIL2 CLI verification failed")
endif()
execute_process(
    COMMAND "${SUCH_EXE}" -c mldsa44_verify -k "${public_key}" -x 00 -s "${legacy_signature}"
    RESULT_VARIABLE wrong_context_result
    OUTPUT_VARIABLE wrong_context_output)
if(NOT wrong_context_result EQUAL 1 OR NOT wrong_context_output MATCHES "FAILED")
    message(FATAL_ERROR "Contextless signature accepted as Phase 1 ML-DSA-44")
endif()
