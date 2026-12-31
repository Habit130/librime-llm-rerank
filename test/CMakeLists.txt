set(EXECUTABLE_OUTPUT_PATH ${PROJECT_BINARY_DIR}/test)

include_directories(../src)

# msvc doesn't export all symbols
if(NOT (WIN32 AND BUILD_SHARED_LIBS))
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_executable(llm_rerank_test
    llm_rerank_filter_test.cc
    llm_scorer_protocol_test.cc
    rerank_plan_test.cc
    recorder_session_test.cc
    switch_config_test.cc
    fact_store_test.cc
    fact_store_tool_test.cc
    fact_migrator_test.cc
    fact_sqlite_terminal_test.cc
    recorder_e2e_test.cc
    recorder_coordinator_test.cc
    llm_rerank_recorder_test.cc
    input_archive_observation_test.cc
    rolling_commit_test.cc
    selective_choice_test.cc
    $<TARGET_OBJECTS:rime-llm-rerank-objs>)
  target_link_libraries(llm_rerank_test
    ${rime_library}
    ${GTEST_LIBRARIES}
    sqlite3)
  if(APPLE)
    target_link_libraries(llm_rerank_test "-framework CoreFoundation")
  endif()
  if(BUILD_SHARED_LIBS)
    target_compile_definitions(llm_rerank_test PRIVATE RIME_IMPORTS)
  endif()
  if(BUILD_MERGED_PLUGINS)
    set(llm_rerank_runtime_target ${rime_library})
  else()
    set(llm_rerank_runtime_target rime-llm-rerank)
  endif()
  set(_llm_rerank_build_predict "")
  if(EXISTS "${CMAKE_SOURCE_DIR}/plugins/predict/CMakeLists.txt")
    set(_llm_rerank_build_predict
      "${CMAKE_BINARY_DIR}/plugins/predict/bin/build_predict")
    message(STATUS
      "llm_rerank_test: librime-predict declared at ${CMAKE_SOURCE_DIR}/plugins/predict")
  else()
    message(STATUS
      "llm_rerank_test: librime-predict absent; prediction e2e will skip")
  endif()
  target_compile_definitions(llm_rerank_test PRIVATE
    LLM_RERANK_DAEMON_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../daemon"
    LLM_RERANK_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/.."
    LLM_RERANK_PYTHON="${Python3_EXECUTABLE}"
    LLM_RERANK_PLUGIN_DYLIB="$<TARGET_FILE:${llm_rerank_runtime_target}>"
    LLM_RERANK_BUILD_PREDICT="${_llm_rerank_build_predict}"
    LLM_RERANK_FACT_STORE_TOOL="$<TARGET_FILE:rime-llm-rerank-fact-store-tool>")

  add_test(NAME llm_rerank_test
    COMMAND llm_rerank_test
    WORKING_DIRECTORY ${EXECUTABLE_OUTPUT_PATH})

  # Interactive finite management-contract driver using the production native
  # producer. No alternate serializer, source format or input-path behavior.
  add_executable(llm_rerank_management_producer_probe
    management_producer_probe.cc
    $<TARGET_OBJECTS:rime-llm-rerank-objs>)
  target_link_libraries(llm_rerank_management_producer_probe ${rime_library} sqlite3)
  if(BUILD_SHARED_LIBS)
    target_compile_definitions(llm_rerank_management_producer_probe PRIVATE RIME_IMPORTS)
  endif()
endif()
