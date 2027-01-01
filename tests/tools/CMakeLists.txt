foreach(tool IN ITEMS bcc-as bcc-cc1 bcc-cpp bcc-lex bcc-diag-demo)
  add_test(NAME tools.${tool}.help COMMAND ${tool} --help)
  add_test(NAME tools.${tool}.invalid COMMAND ${tool} --unknown-option)
  set_tests_properties(tools.${tool}.invalid PROPERTIES WILL_FAIL TRUE)
endforeach()

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/inc/value.h" "#define VALUE 42\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/input.c"
  "#include <value.h>\nint x = VALUE;\n#define END 1\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/input.s" ".text\nret\n")

add_test(NAME tools.assemble COMMAND bcc-as -o out.o input.s)
add_test(NAME tools.tokens COMMAND bcc-lex input.c)
set_tests_properties(tools.tokens PROPERTIES PASS_REGULAR_EXPRESSION "identifier 'int'")

add_test(NAME tools.emit-ir COMMAND bcc-cc1 -emit-ir -I. -I inc input.c)
set_tests_properties(tools.emit-ir PROPERTIES PASS_REGULAR_EXPRESSION "@x = global i32 42")
add_test(NAME tools.syntax COMMAND bcc-cc1 -fsyntax-only -Iinc input.c)

add_test(NAME tools.preprocess COMMAND bcc-cpp -E -P -I inc input.c)
set_tests_properties(tools.preprocess PROPERTIES PASS_REGULAR_EXPRESSION "int x = 42")
add_test(NAME tools.macros COMMAND bcc-cpp -dM -Iinc input.c)
set_tests_properties(tools.macros PROPERTIES PASS_REGULAR_EXPRESSION "#define VALUE 42")
add_test(NAME tools.defines COMMAND bcc-cpp -dD -P -Iinc input.c)
set_tests_properties(tools.defines PROPERTIES PASS_REGULAR_EXPRESSION "\n#define END 1")

add_test(NAME tools.dependencies COMMAND bcc-cpp -M -MTcustom -Iinc input.c)
set_tests_properties(tools.dependencies PROPERTIES PASS_REGULAR_EXPRESSION "custom: input.c inc/value.h")
add_test(NAME tools.user-dependencies COMMAND bcc-cpp -MM -MT custom -Iinc input.c)
set_tests_properties(tools.user-dependencies PROPERTIES
  PASS_REGULAR_EXPRESSION "custom: input.c" FAIL_REGULAR_EXPRESSION "value.h")

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/digraph.c"
  "%:define ID(x) x\nID(<): ID(<)% ID(:)> ID(%)> ID(%): ID(%:)%:\n")
add_test(NAME tools.digraph-spacing COMMAND bcc-cpp -E -P digraph.c)
set_tests_properties(tools.digraph-spacing PROPERTIES
  PASS_REGULAR_EXPRESSION "< : < % : > % > % : %: %:")

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ucn.c" [=[
int \N{LATIN CAPITAL LETTER A WITH GRAVE} = 2;
int main(void) { int 字 = À; return \u5B57; }
]=])
add_test(NAME tools.ucn-ir COMMAND bcc-cc1 -emit-ir ucn.c)
set_tests_properties(tools.ucn-ir PROPERTIES
  PASS_REGULAR_EXPRESSION [=[@"\\C3\\80" = global i32 2]=])
