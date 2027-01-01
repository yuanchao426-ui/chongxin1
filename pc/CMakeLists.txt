cmake_minimum_required(VERSION 3.20)
project(WiCam CXX)
set(CMAKE_CXX_STANDARD 17)
add_executable(WiCam WIN32 main.cpp)
target_compile_options(WiCam PRIVATE /utf-8)
target_include_directories(WiCam PRIVATE "${FFMPEG_DIR}/include" "${SOFTCAM_DIR}/dist/include")
target_link_libraries(WiCam PRIVATE
  "${FFMPEG_DIR}/lib/avcodec.lib" "${FFMPEG_DIR}/lib/avutil.lib" "${FFMPEG_DIR}/lib/swscale.lib"
  "${SOFTCAM_DIR}/dist/lib/x64/softcam.lib" ws2_32 user32 gdi32 ole32)
