# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
#
# Native host CMake test harness compiling the REAL Board v4 C++20 production
# modules (M1/M2/M3) directly on Windows (MSVC) or Linux (GCC/Clang).

cmake_minimum_required(VERSION 3.20)
project(pitrac_v4_replay_tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(IMGPROC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")

add_executable(test_v4_pipeline
    test_v4_pipeline.cpp
    "${IMGPROC_DIR}/v4_hardware_profile.cpp"
    "${IMGPROC_DIR}/v4_board_client.cpp"
    "${IMGPROC_DIR}/v4l2_mira220_backend.cpp"
    "${IMGPROC_DIR}/shot_joiner.cpp"
    "${IMGPROC_DIR}/v2_pulse_matcher.cpp"
    "${IMGPROC_DIR}/stereo_reconstructor.cpp"
    "${IMGPROC_DIR}/v2_spin_estimator.cpp"
    "${IMGPROC_DIR}/v2_shot_pipeline.cpp"
    "${IMGPROC_DIR}/v4_shot_session.cpp"
    "${IMGPROC_DIR}/v4_ball_refiner.cpp"
    "${IMGPROC_DIR}/v4_rig_loader.cpp"
    "${IMGPROC_DIR}/v4_dataset_archive.cpp"
)

target_include_directories(test_v4_pipeline PRIVATE "${IMGPROC_DIR}")

find_package(OpenCV QUIET COMPONENTS core imgproc)
if(OpenCV_FOUND)
    target_sources(test_v4_pipeline PRIVATE "${IMGPROC_DIR}/spin_surface.cpp")
    target_include_directories(test_v4_pipeline SYSTEM PRIVATE ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(test_v4_pipeline PRIVATE ${OpenCV_LIBS})
    target_compile_definitions(test_v4_pipeline PRIVATE PITRAC_HAVE_OPENCV=1)
endif()

if(MSVC)
    target_compile_options(test_v4_pipeline PRIVATE /W4 /WX /D_CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(test_v4_pipeline PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_test(NAME v4_pipeline_replay COMMAND test_v4_pipeline)
