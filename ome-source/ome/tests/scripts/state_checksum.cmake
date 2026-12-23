# P45: the state checksum is a pure function of the request stream. Two fresh
# ome_replay processes must print identical checkpoint logs, and both must
# match the committed golden log, which pins the canonical encoding and hash
# across builds, compilers and hosts. Regenerate the golden file only when
# kStateFormat changes.
#
# cmake -DREPLAY=... -DWORK=... -DGOLDEN=... -P state_checksum.cmake
foreach(var REPLAY WORK GOLDEN)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "${var} is not set")
  endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
execute_process(COMMAND "${REPLAY}" --generate "${WORK}/flow.bin" 20000 42
                RESULT_VARIABLE rc)
if(rc)
  message(FATAL_ERROR "generate failed: ${rc}")
endif()
foreach(run first second)
  execute_process(COMMAND "${REPLAY}" --checksum 997 "${WORK}/flow.bin" 2:prorata,3:split40
                  OUTPUT_FILE "${WORK}/${run}.state" RESULT_VARIABLE rc ERROR_QUIET)
  if(rc)
    message(FATAL_ERROR "checksum run ${run} failed: ${rc}")
  endif()
  file(READ "${WORK}/${run}.state" ${run})
endforeach()
if(NOT first STREQUAL second)
  message(FATAL_ERROR "two fresh processes disagree:\n${first}\n---\n${second}")
endif()
file(READ "${GOLDEN}" golden)
string(REPLACE "\r" "" golden "${golden}")  # Tolerate a CRLF checkout.
if(NOT first STREQUAL golden)
  message(FATAL_ERROR "checkpoint log differs from ${GOLDEN}:\n${first}")
endif()
string(REGEX MATCHALL "\n" lines "${first}")
list(LENGTH lines count)
message(STATUS "state checksums match the golden log (${count} lines)")
