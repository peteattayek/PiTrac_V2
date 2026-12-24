# SPDX-License-Identifier: GPL-2.0-only 
#
# Copyright (C) 2022-2025, Verdant Consultants, LLC.
#


project('pitrac_lm', 'c', 'cpp',
    meson_version : '>= 0.61',
    version : '0.0.1',
    default_options : [
        'werror=true',
        'warning_level=2',
        'b_lto=true',
        'cpp_std=c++20',
    ],
    license : 'LGPL 2.1+')

add_global_arguments('-Wno-deprecated-enum-enum-conversion', language : 'cpp')
add_global_arguments('-Wno-deprecated-declarations', language : 'cpp')
add_global_arguments('-Wno-comment', language : 'cpp')
add_global_arguments('-Wno-unused', language : 'cpp')
add_global_arguments('-Wno-error', language : 'cpp')
add_global_arguments('-D_FILE_OFFSET_BITS=64', language : 'cpp')
add_global_arguments('-DLIBCXX_ENABLE_INCOMPLETE_FEATURES=ON', language : 'cpp')
add_global_arguments('-DBOOST_LOG_DYN_LINK', language : 'cpp')
add_global_arguments('-DBOOST_BIND_GLOBAL_PLACEHOLDERS', language : 'cpp')
# NCNN is the primary inference backend
add_global_arguments('-DHAS_NCNN', language : 'cpp')
add_global_arguments('-DPITRAC_HAVE_OPENCV=1', language : 'cpp')


fs = import('fs')

# TBD FIX - The following may be redundant of the above options
cpp_arguments = ['-pedantic', '-Wno-unused-parameter', '-faligned-new', '-DBOOST_LOG_DYN_LINK', '-Wno-error']

# Needed for file sizes > 32-bits.
cpp_arguments += '-D_FILE_OFFSET_BITS=64'

# We need a relatively recent version of gcc that will support c++20

cxx = meson.get_compiler('cpp')
cpu = host_machine.cpu()
neon = get_option('neon_flags')

if cxx.get_id() == 'gcc'
    cpp_arguments += '-Wno-psabi'
endif

if cpu == 'aarch64' or neon == 'arm64'
    cpp_arguments += [
        '-mcpu=cortex-a76',
        '-ftree-vectorize',
        '-falign-functions=16',
        '-falign-loops=16',
        '-fomit-frame-pointer',
        # Keep strict IEEE-754 finite/NaN/signed-zero semantics (NO -ffast-math)
        # so fail-closed std::isfinite() metrology & rig validation gates stay intact.
        '-funroll-loops',
        '-fprefetch-loop-arrays',
        '-falign-jumps=16',
        '-moutline-atomics'
    ]
elif neon == 'armv8-neon'
    cpp_arguments += ['-mfpu=neon-fp-armv8', '-ftree-vectorize']
endif

ssl_dep = dependency('openssl', required : true)

libcamera_dep = dependency('libcamera', required : true)
if libcamera_dep.version().version_compare('>=0.8.0')
    add_global_arguments('-DPITRAC_LIBCAMERA_0_8', language : 'cpp')
endif
thread_dep = dependency('threads', required : true)
opencv_dep = dependency('opencv4', required : true, version : '>=4.9.0', include_type: 'system',)

lgpio_dep = dependency('lgpio', required : true)
fmt_dep = dependency('fmt', required : true)

boost_dep = dependency('boost', method: 'pkg-config', version : '>=1.74.0', modules : ['timer', 'log', 'thread', 'filesystem', 'regex'])

ncnn_dep = dependency('ncnn', required : true)
omp_dep = dependency('openmp', language : 'cpp', required : false)
if not omp_dep.found()
    omp_dep = declare_dependency(link_args : '-lgomp')
endif


summary({
            'location' : libcamera_dep.get_variable('libdir'),
            'version' : libcamera_dep.version()
        },
        section : 'libcamera')

rpicam_app_src = []
rpicam_app_dep = [libcamera_dep, lgpio_dep]

conf_data = configuration_data()

pitrac_lm_module_deps = [
	libcamera_dep, thread_dep, opencv_dep, lgpio_dep, rpicam_app_dep,
	fmt_dep, boost_dep, ssl_dep, ncnn_dep, omp_dep,]

# Before subdir('core'), which rebinds boost_dep to program_options only
e6_auth_deps = [ boost_dep, ssl_dep, thread_dep ]
v4_camd_deps = [ opencv_dep, ncnn_dep, omp_dep, thread_dep, boost_dep ]


subdir('core')
subdir('encoder')
subdir('image')
subdir('output')
subdir('preview')
subdir('post_processing_stages')

configure_file(output : 'config.h', configuration : conf_data)

# Generate a version string.
version_cmd = [meson.project_source_root() / 'utils' / 'version.py', meson.project_version()]

# Check if a version.gen file is present.
# This would have been generated from the meson dist command.
dist_version_file = meson.project_source_root() / 'version.gen'
if fs.is_file(dist_version_file)
    version_cmd += fs.read(dist_version_file)
endif

version_cpp = vcs_tag(command : version_cmd,
                      replace_string: '@VER@',
                      input : meson.project_source_root() / 'core' / 'version.cpp.in',
                      output : 'version.cpp',
                      fallback : meson.project_version())

rpicam_app_src += version_cpp


enable_recompile_closed_source = get_option('enable_recompile_closed_source')
enable_compile_on_pi4 = get_option('enable_compile_on_pi4')

# TBD - This is mostly deprecated.  Delete soon!
if enable_compile_on_pi4
  message('Compiling on a Pi 4')
  add_global_arguments('-DPITRAC_COMPILING_ON_PI_4', language : 'cpp')
else
  message('Compiling on a Pi 5')
endif

closed_source_object_files = []
pitrac_lm_sources = []
e6_auth_sources = [ 'e6_auth_shim.cpp' ]

if enable_recompile_closed_source 
    message('Recompiling closed source code')
    run_command('cp', '/home/USERNAME/Dev/ClosedSourceCode/gs_e6_response.cpp.FULL', 'gs_e6_response.cpp', check:true)
    run_command('cp', '/home/USERNAME/Dev/ClosedSourceCode/obfuscate.h', 'obfuscate.h', check:true)
    e6_auth_sources += ([ 'gs_e6_response.cpp' ])
    e6_auth_deps += ([ opencv_dep.partial_dependency(compile_args : true, includes : true) ])
endif

has_closed_e6 = false
if not enable_recompile_closed_source
    if fs.is_file('./ClosedSourceObjectFiles/gs_e6_response.cpp.o') and fs.size('./ClosedSourceObjectFiles/gs_e6_response.cpp.o') > 0
        message('Using pre-compiled closed object_code')
        r = run_command ( 'cp', '-f', './ClosedSourceObjectFiles/gs_e6_response.cpp.o', '.', check:true)
        closed_source_object_files += (['gs_e6_response.cpp.o'])
        has_closed_e6 = true
    else
        message('Closed-source E6 object absent — building open-source pitrac_lm without closed E6 blob')
    endif
endif

libav_dep_names = ['libavcodec', 'libavdevice', 'libavformat', 'libavutil', 'libswresample']
libav_deps = []

pitrac_lm_sources += ([
                        'ED.cpp',
                        'EDColor.cpp',
                        'EDPF.cpp',
			'lm_main.cpp',
			'gs_globals.cpp',
			'gs_fsm.cpp',
			'cam2_thread.cpp',
			'libcamera_interface.cpp',
			'libcamera_jpeg.cpp',
			'ball_watcher.cpp',
			'ball_watcher_image_buffer.cpp',
			'ball_image_proc.cpp',
			'ball_geometry.cpp',
			'ncnn_detector.cpp',
			'spin_predictor.cpp',
			'spin_surface.cpp',
			'pulse_strobe.cpp',
			'pico_strobe_client.cpp',
			'colorsys.cpp',
			'cv_utils.cpp',
			'EllipseDetectorCommon.cpp',
			'EllipseDetectorYaed.cpp',
			'golf_ball.cpp',
			'gs_automated_testing.cpp',
			'gs_calibration.cpp',
			'gs_camera.cpp',
			'gs_clubs.cpp',
			'gs_club_data.cpp',
			'gs_options.cpp',
			'gs_config.cpp',
			'gs_shot_parameters.cpp',
			'logging_tools.cpp',
			'gs_events.cpp',
			'worker_thread.cpp',
			'camera_hardware.cpp',
                        'gs_results.cpp',
                        'gs_ui_system.cpp',
                        'gs_result_types.cpp',
                        'gs_http_client.cpp',
                        'v4_hardware_profile.cpp',
                        'v4_board_client.cpp',
                        'v4l2_mira220_backend.cpp',
                        'shot_joiner.cpp',
                        'v2_pulse_matcher.cpp',
                        'stereo_reconstructor.cpp',
                        'v2_spin_estimator.cpp',
                        'v2_shot_pipeline.cpp',
                        'v4_shot_session.cpp',
                        'v4_ball_refiner.cpp',
                        'v4_classical_ball_detector.cpp',
                        'v4_rig_loader.cpp',
                        'v4_dataset_archive.cpp',
])

pitrac_lm_sources += ([
			rpicam_app_src,
])


pitrac_lm_include_dirs = ([ 
		'.', 
		'/usr/include/apr-1.0',
])



pitrac_lm_module_deps += ([
			rpicam_app_dep,
])

exec = executable('pitrac_lm',
	pitrac_lm_sources,
	include_directories : pitrac_lm_include_dirs,
	install : true,
	dependencies : pitrac_lm_module_deps,
	cpp_args : cpp_arguments
	)

camd_exec = executable('pitrac_v4_camd',
	[
		'v4_camd_main.cpp',
		'v4_hardware_profile.cpp',
		'v4l2_mira220_backend.cpp',
		'ncnn_detector.cpp',
	],
	include_directories : pitrac_lm_include_dirs,
	install : true,
	install_dir : '/usr/lib/pitrac',
	dependencies : v4_camd_deps,
	cpp_args : cpp_arguments,
	link_args : ['-Wno-error=stringop-overflow'],
	override_options : ['werror=false'],
	)

v4_replay_exec = executable('pitrac_v4_replay',
	[
		'v4_replay_cli.cpp',
		'v4_dataset_archive.cpp',
		'v4_rig_loader.cpp',
		'v4l2_mira220_backend.cpp',
		'v4_ball_refiner.cpp',
		'v4_classical_ball_detector.cpp',
		'stereo_reconstructor.cpp',
		'v2_pulse_matcher.cpp',
		'v2_spin_estimator.cpp',
		'v2_shot_pipeline.cpp',
		'ncnn_detector.cpp',
		'spin_predictor.cpp',
		'spin_surface.cpp',
	],
	include_directories : pitrac_lm_include_dirs,
	install : true,
	install_dir : '/usr/lib/pitrac',
	dependencies : v4_camd_deps,
	cpp_args : cpp_arguments,
	link_args : ['-Wno-error=stringop-overflow'],
	override_options : ['werror=false'],
	)

if enable_recompile_closed_source or has_closed_e6
    e6_auth_lib = shared_library('pitrac_e6',
    	e6_auth_sources,
    	install : true,
    	install_dir : '/usr/lib/pitrac',
    	objects : closed_source_object_files,
    	dependencies : e6_auth_deps,
    	cpp_args : cpp_arguments
    	)
endif

# Hacky two targets, because can't figure out how to execute more than one command
# per  target.  TBD
if enable_recompile_closed_source
    custom_target('post_build1',
      depends: e6_auth_lib,  # Ensure the library is built first
      input: e6_auth_lib,
      output: 'dummy_file1',  # NOTE - command will execute in the build directory
      command: [ 'cp', '-f', './libpitrac_e6.so.p/gs_e6_response.cpp.o', '../ClosedSourceObjectFiles'],
      build_by_default : true
    )

    custom_target('post_build2',
      depends: e6_auth_lib,  # Ensure the library is built first
      input: e6_auth_lib,
      output: 'dummy_file2',  # NOTE - command will execute in the build directory
      command: [ 'cp', '-f', './libpitrac_e6.so.p/gs_e6_response.cpp.o', '..'],
      build_by_default : true
    )
endif

summary({
            'libav encoder' : enable_libav,
            'drm preview' : enable_drm,
            'egl preview' : enable_egl,
            'qt preview' : enable_qt,
            'OpenCV postprocessing' : enable_opencv,
            'IMX500 postprocessing' : get_option('enable_imx500'),
        },
        bool_yn : true, section : 'Build configuration')

