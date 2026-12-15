# Desktop simulator of the watch UI (macOS/Linux, needs SDL2: brew install sdl2).
#   cmake -S sim -B sim/build && cmake --build sim/build -j && ./sim/build/watch_sim
cmake_minimum_required(VERSION 3.16)
project(watch_sim C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_BUILD_TYPE Release)
find_package(SDL2 REQUIRED)

set(FW ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(LVGL_DIR ${FW}/.pio/libdeps/watch/lvgl)   # the same LVGL PlatformIO downloaded for the watch
file(GLOB_RECURSE LVGL_SRC ${LVGL_DIR}/src/*.c)
add_library(lvgl STATIC ${LVGL_SRC})
target_include_directories(lvgl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${LVGL_DIR} ${SDL2_INCLUDE_DIRS})
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE)
target_link_libraries(lvgl PUBLIC SDL2::SDL2)

file(GLOB FONTS ${FW}/src/fonts/*.c)
add_executable(watch_sim sim_main.cpp ${FW}/src/ui.cpp ${FW}/src/apps.cpp ${FW}/src/notif.cpp ${FONTS})
target_include_directories(watch_sim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/shim ${FW}/src)
target_compile_definitions(watch_sim PRIVATE WATCH_SIM)
target_link_libraries(watch_sim PRIVATE lvgl)
