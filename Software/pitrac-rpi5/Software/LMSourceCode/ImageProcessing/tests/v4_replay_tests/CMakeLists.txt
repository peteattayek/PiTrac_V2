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

find_package(OpenMP QUIET)
find_package(OpenCV QUIET COMPONENTS core imgproc)

set(V4_CORE_SOURCES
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

add_executable(test_v4_pipeline
    test_v4_pipeline.cpp
    ${V4_CORE_SOURCES}
)
target_include_directories(test_v4_pipeline PRIVATE "${IMGPROC_DIR}")

add_executable(test_cone_refiner
    test_cone_refiner.cpp
    ${V4_CORE_SOURCES}
)
target_include_directories(test_cone_refiner PRIVATE "${IMGPROC_DIR}")

set(V4_ALL_TEST_TARGETS test_v4_pipeline test_cone_refiner)

if(OpenCV_FOUND)
    target_sources(test_v4_pipeline PRIVATE
        "${IMGPROC_DIR}/spin_surface.cpp"
        "${IMGPROC_DIR}/v4_classical_ball_detector.cpp"
    )
    add_executable(test_zero_ml_spin
        test_zero_ml_spin.cpp
        ${V4_CORE_SOURCES}
    )
    target_include_directories(test_zero_ml_spin PRIVATE "${IMGPROC_DIR}")
    list(APPEND V4_ALL_TEST_TARGETS test_zero_ml_spin)

    foreach(_t IN LISTS V4_ALL_TEST_TARGETS)
        target_include_directories(${_t} SYSTEM PRIVATE ${OpenCV_INCLUDE_DIRS})
        target_link_libraries(${_t} PRIVATE ${OpenCV_LIBS})
        target_compile_definitions(${_t} PRIVATE PITRAC_HAVE_OPENCV=1)
    endforeach()
endif()

foreach(_t IN LISTS V4_ALL_TEST_TARGETS)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(${_t} PRIVATE OpenMP::OpenMP_CXX)
    endif()
    if(MSVC)
        target_compile_options(${_t} PRIVATE /W4 /WX /D_CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${_t} PRIVATE -Wall -Wextra -Werror)
    endif()
endforeach()

enable_testing()
add_test(NAME v4_pipeline_replay COMMAND test_v4_pipeline)
add_test(NAME v4_cone_refiner COMMAND test_cone_refiner)
if(OpenCV_FOUND)
    add_test(NAME v4_zero_ml_spin COMMAND test_zero_ml_spin)
endif()
