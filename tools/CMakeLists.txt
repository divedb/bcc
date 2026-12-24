# Tool binaries land in <build>/bin/, matching the LLVM layout this tree
# mirrors: sources in tools/, binaries in build/bin/.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(token_dump token_dump.cc)
target_link_libraries(token_dump PRIVATE bcc_lex)
target_compile_features(token_dump PUBLIC cxx_std_20)

add_executable(pp_dump pp_dump.cc)
target_link_libraries(pp_dump PRIVATE bcc_pp bcc_builtin_headers)
target_compile_features(pp_dump PUBLIC cxx_std_20)

add_executable(cc_dump cc_dump.cc)
target_link_libraries(cc_dump PRIVATE bcc_parse bcc_codegen bcc_builtin_headers
                                      CLI11::CLI11)
target_compile_features(cc_dump PUBLIC cxx_std_20)

add_executable(diag_demo diag_demo.cc)
target_link_libraries(diag_demo PRIVATE bcc_basic)
target_compile_features(diag_demo PUBLIC cxx_std_20)

add_executable(bcc_as_tool bcc_as.cc)
set_target_properties(bcc_as_tool PROPERTIES OUTPUT_NAME bcc-as)
target_link_libraries(bcc_as_tool PRIVATE bcc_as CLI11::CLI11)
target_compile_features(bcc_as_tool PUBLIC cxx_std_20)
