# browser/components/duktape/CMakeLists.txt
idf_component_register(SRCS "duktape.c" INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -w)
# duk_config.h calls js_timeout(), which main provides
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u js_timeout")
