# Resolver test without the game: qvfr_resolve_test <exe> reads the exe file and runs the render library's resolver
# on it.
add_executable(qvfr_resolve_test main.cpp ../render/resolve.cpp)
target_include_directories(qvfr_resolve_test PRIVATE ../render ${PROJECT_SOURCE_DIR}/third_party/minhook/src)
target_link_libraries(qvfr_resolve_test PRIVATE minhook bcrypt version)
target_compile_options(qvfr_resolve_test PRIVATE /W4)
