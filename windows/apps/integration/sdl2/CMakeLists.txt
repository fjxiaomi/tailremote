cmake_minimum_required(VERSION 3.24)
project(RemotePointerTest LANGUAGES CXX)

# 仅构建独立测试程序，使用开发者提供的 SDL2 SDK，不获取依赖、不修改任何游戏。
set(SDL2_SDK "" CACHE PATH "SDL2 的 Visual C++ 开发包目录")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(arch x64)
else()
    set(arch x86)
endif()
set(sdl_lib "${SDL2_SDK}/lib/${arch}")
if(NOT EXISTS "${SDL2_SDK}/include/SDL.h" OR NOT EXISTS "${sdl_lib}/SDL2.lib" OR NOT EXISTS "${sdl_lib}/SDL2.dll")
    message(FATAL_ERROR "请用 -DSDL2_SDK 指定与目标架构匹配的 SDL2 开发包目录")
endif()
enable_testing()
foreach(probe IN ITEMS test_remote_pointer test_frame_click)
    add_executable(${probe} ${probe}.cpp)
    target_compile_features(${probe} PRIVATE cxx_std_17)
    target_compile_definitions(${probe} PRIVATE SDL_MAIN_HANDLED WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(${probe} PRIVATE /utf-8 /W4)
    target_include_directories(${probe} PRIVATE "${SDL2_SDK}/include")
    target_link_libraries(${probe} PRIVATE user32 "${sdl_lib}/SDL2.lib")
    add_test(NAME ${probe} COMMAND ${probe})
    set_tests_properties(${probe} PROPERTIES TIMEOUT 18 RUN_SERIAL TRUE)
endforeach()
# 两个程序使用同一输出目录，并行构建时只复制一次运行库。
add_custom_target(sdl_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_frame_click>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${sdl_lib}/SDL2.dll" "$<TARGET_FILE_DIR:test_frame_click>/SDL2.dll" VERBATIM)
add_dependencies(test_remote_pointer sdl_runtime)
add_dependencies(test_frame_click sdl_runtime)
