/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2025, Verdant Consultants, LLC.
 */

// ImageProcessing.cpp { This file contains the main test function. Program execution begins and ends there.
//

#include <boost/timer/timer.hpp>

#include <opencv2/calib3d/calib3d.hpp>

#include <algorithm>
#include <iostream>
#include <cstring>
#include <filesystem>
#include <signal.h>
#include <atomic>

#include "gs_globals.h"
#include "golf_ball.h"
#include "gs_options.h"
#include "gs_ui_system.h"
#include "gs_config.h"
#include "gs_results.h"
#include "gs_camera.h"

#include "logging_tools.h"
#include "colorsys.h"
#include "ball_image_proc.h"
#include "cv_utils.h"
#include "gs_camera.h"
#include "gs_config.h"
#include "pulse_strobe.h"


#include "gs_calibration.h"
#include "gs_automated_testing.h"

#include "gs_fsm.h"
#include "gs_http_client.h"
#include "libcamera_interface.h"
#include "v4_hardware_profile.hpp"
#include "v4_board_client.hpp"
#include "v4l2_mira220_backend.hpp"
#include "v4_shot_session.hpp"
#include "v4_ball_refiner.hpp"
#include "v4_classical_ball_detector.hpp"
#ifdef _OPENMP
#include <omp.h>
#endif
#include "v4_rig_loader.hpp"
#include "v4_dataset_archive.hpp"
#include "ncnn_detector.hpp"
#include "spin_predictor.hpp"
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif


namespace fs = std::filesystem;

using namespace golf_sim;

const double kLocationTolerancePercent = 10;


// The result files we create will be prefixed with this
static constexpr std::string_view TEST_IMAGE_PREFIX = "TEST_RESULT_GetBall_";

std::string kBaseTestDir = "Will be set from the .json configuration file";

// The web server only learns that an auto calibration failed from the exit code.
static int run_exit_code = 0;


void test_image(std::string_view subdir, std::string_view filename) {
    BOOST_LOG_FUNCTION();

    fs::path dir(subdir);
    fs::path file(filename);
    fs::path fullPath = dir / file;
    std::string fname = fullPath.generic_string();

    GolfBall ball;

    boost::to_lower(fname);
    size_t i = fname.find("clr-");

    std::string color;
    if (i > 0) {
        color = fname.substr(i);
    }

    if (!color.empty()) {

        boost::to_lower(color);

        if (color.find("white") > 0) {
            ball.ball_color_ = GolfBall::BallColor::kWhite;
        }
        else if (color.find("orange") > 0) {
            ball.ball_color_ = GolfBall::BallColor::kOrange;
        }
        else if (color.find("yellow") > 0) {
            ball.ball_color_ = GolfBall::BallColor::kYellow;
        }
        else if (color.find("green") > 0) {
            ball.ball_color_ = GolfBall::BallColor::kOpticGreen;
        }
        else {
            // For this part of our test suite, if there is no specified color, white(not kUnknown) is our best bet
            ball.ball_color_ = GolfBall::BallColor::kWhite;
        }
    }

    BallImageProc *ip = BallImageProc::get_ball_image_processor();

    cv::Mat img = cv::imread(fname, cv::IMREAD_COLOR);
    ip->image_name_ = fname;

    cv::Rect nullROI;
    std::vector<GolfBall> return_balls;
    bool result = ip->GetBall(img, ball, return_balls, nullROI, BallImageProc::BallSearchMode::kFindPlacedBall );

    if (!result || return_balls.empty()) {
        GS_LOG_MSG(error, "GetBall() failed to get a ball.");
        return;
    }

    GolfBall result_ball = return_balls.front();

    // If there were any debugging windows, get rid of them now
    cv::destroyAllWindows();

    // Create a single output file with the result overlaid on the original image, along with
    // whatever other debug images that we want.

    /******  THIS FUNCTION SHOULD BE DELETED - TBD
    cv::Mat outputImage;

    auto ncFinalArray = nc::NdArray<nc::uint8>(ip->final_result_image_.data, ip->final_result_image_.rows, ip->final_result_image_.cols);
    auto ncCandidatesArray = nc::NdArray<nc::uint8>(ip->candidates_image_.data, ip->candidates_image_.rows, ip->candidates_image_.cols);
    auto ncOutputImage = nc::hstack({ ncFinalArray, ncCandidatesArray });

    outputImage = CvUtils::ConvertNDArrayToMat(ncOutputImage);

    fs::path outputDir(subdir);
    fs::path outputFile(std::string(TEST_IMAGE_PREFIX).append(filename));
    fs::path outputFullPath = outputDir / outputFile;
    std::string outputFileName = outputFullPath.generic_string();

    cv::imwrite(outputFileName, outputImage);

    LoggingTools::ShowImage(fname, outputImage);
    ****/
}

void test_certain_images() {

    test_image("./Images/", "FakePiCameraPhotoOfGolfBall-Clr-Green-Flat.png");
    test_image("./Images/", "WedgeNextToOrangeBall-Clr-Orange.png");
    test_image("./Images/", "FirstPiV1CamBall-Clr-Yellow.jpeg");
    test_image("./Images/", "AboutToBeHitLoRes-Clr-White.jpg");
    test_image("./Images/", "JustHitByIronToRight-Clr-White.png");
    test_image("./Images/", "JustHitSlightBlurClub-Clr-White.png");
    test_image("./Images/", "WedgeNextToOrangeBall-Clr-Orange.jpg");
    test_image("./Images/", "HitClubGoneWithFlyingTee-Clr-White.png");
    test_image("./Images/", "IMG_7713-Clr-Yellow.jpg");
}



void WalkDirectoryTree(const fs::path& pathToScan, int level = 0) {
    for (const auto& entry : fs::directory_iterator(pathToScan)) {
        const auto filenameStr = entry.path().filename().string();
        if (entry.is_directory() && (filenameStr.find("IGNORE") != std::string::npos) ) {
            // Recurse to any sub-directories
            WalkDirectoryTree(entry, level + 1);
        }
        else if (entry.is_regular_file()) {
            if (((filenameStr.find(".png") > 0) &&
                (filenameStr.find(".jpg") > 0) &&
                (filenameStr.find(".jpeg") > 0)) &&
                ((filenameStr.find("IGNORE") == std::string::npos) &&
                    (filenameStr.find("TEST_IMAGE_PREFIX") == std::string::npos))
                ) {
                test_image(pathToScan.generic_string(), filenameStr);
            }
        }
        else
            std::cout << "(ignoring)" << filenameStr << "\n";
    }
}

void test_all_test_files() {
//    std::string rootdir = "D:/GolfSim/C++Code/GolfSim/ImageProcessing/Images";
    std::string rootdir = "D:/GolfSim/TestPictures";


    WalkDirectoryTree(rootdir);
}

void test_calibrated_location(std::string twoFootImgName, std::string threeFootImgName, std::string fourFootImgName) {

    cv::Mat img = cv::imread(twoFootImgName);
    LoggingTools::ShowImage(twoFootImgName, img);

    // Test of the GetCalibratedBall function
    GolfSimCamera c;
    GolfBall b;

    std::vector<cv::Vec3d> camera_positions_from_origin = std::vector<cv::Vec3d>({ GolfSimCamera::kCamera1PositionsFromExpectedBallMeters, GolfSimCamera::kCamera2PositionsFromExpectedBallMeters });
    bool success = c.GetCalibratedBall(c, img, b);

    // Now, test the calibration by seeing if the same ball can be found using the calibrated ball
    GS_LOG_TRACE_MSG(trace, "GET BALL LOCATION AGAIN FOR 2 FEET");
    GolfBall newBall;
    success = c.GetCurrentBallLocation(c, img, b, newBall);

    if (!threeFootImgName.empty()) {
        // This original HSV masking range from the calibration is not working well.Try a lower H ?
        // b.ball_hsv_range_ = [(0, 0, 175), (175, 102, 255)]
        GS_LOG_TRACE_MSG(trace, "GET BALL LOCATION FOR 3 FEET");
        img = cv::imread(threeFootImgName);

        // TBD - Consider the fact that the ball should be no larger than the radius of the last found
        // ball, and should have that ball"s average color
        success = c.GetCurrentBallLocation(c, img, b, newBall);
        // TBD _ FIX b.average_color_, b.median_color_, b.std_color_ = cu.GetBallColorRgb(c.img, newBall.ball_circle_)
    }

    if (!fourFootImgName.empty()) {
        GS_LOG_TRACE_MSG(trace, "GET BALL LOCATION FOR 4 FEET");
        img = cv::imread(fourFootImgName);
        success = c.GetCurrentBallLocation(c, img, b, newBall);
    }
}



bool testProjection() {

    cv::Mat ball1Img, ball2Img;
    GolfBall ball1, ball2;


    std::string kBaseTestDir = "D:\\GolfSim\\C++Code\\GolfSim\\ImageProcessing\\";


    // We prefer the command-line setting even if there's one in the .json config file
    if (!GolfSimOptions::GetCommandLineOptions().base_image_logging_dir_.empty()) {
        kBaseTestDir = GolfSimOptions::GetCommandLineOptions().base_image_logging_dir_;
    }
    else {
        // Attempt to get the image logging directory from the .json config file
#ifdef __unix__
        GolfSimConfiguration::SetConstant("gs_config.logging.kLinuxBaseImageLoggingDir", kBaseTestDir);
#else
        GolfSimConfiguration::SetConstant("gs_config.logging.kPCBaseImageLoggingDir", kBaseTestDir);
#endif
    }


    const std::string k0_DegreeBallFileName_00 = kBaseTestDir + "test_ball_masked_0_deg_dulled.png";
    const std::string k45_DegreeBallFileName_00 = kBaseTestDir + "test_ball_masked_45_deg_dulled.png";

    ball1Img = cv::imread(k0_DegreeBallFileName_00, cv::IMREAD_COLOR);
    ball2Img = cv::imread(k45_DegreeBallFileName_00, cv::IMREAD_COLOR);

    /*
    gfilters = create_gaborfilter()
    image_g = apply_filter(myimage, gfilters)

    min_interval = 120
    max_interval = 250
    image_edge_g = cv2.Canny(image_g, min_interval, max_interval)

    // Create a simple matrix of 3D points
    // cv::Mat<> test3DPoints{ {0,0,1} }

    std::vector<cv::Point3i> test2DPoints{ {0,0,1}, {1,0,0} };
    */
    return true;
}

void showVisualization() {
    /* TBD - probably too much work to get Viz working
    ///Createawindow
    viz::Viz3dmyWindow("VizDemo");
    ///Starteventloop
    myWindow.spin();

    ///Eventloopisoverwhenpressedq,Q,e,E cout<<"Firsteventloopisover"<<endl;
    ///Accesswindowviaitsname
    viz::Viz3dsameWindow=viz::getWindowByName("VizDemo");
    /// ///Starteventloop
    sameWindow.spin();
    /// ///Eventloopisoverwhenpressedq,Q,e,E
    cout<<"Secondeventloopisover"<<endl;
    /// ///Eventloopisoverwhenpressedq,Q,e,E
    /// ///Starteventlooponcefor1millisecond
    sameWindow.spinOnce(1,true);

    while (!sameWindow.wasStopped()) {
        ///Interactwithwindow

        ///Eventloopfor1millisecond
        sameWindow.spinOnce(1,true);
    }
    */
}


bool testSpinDetection() {

    /*
    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_00d_3280w_bright_00.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_14d_3280w_bright_00.png";

    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_00d_2592w_bright_01.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_08d_2592w_bright_01.png";

    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_00d_2592w_bright_00.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_45d_2592w_bright_00.png";

    const std::string k0_DegreeBallFileName_00 = k"test_ball_spin_strong_landmarks_00d_2592w_bright_01.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_35d_2592w_bright_01.png";

    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_00d-x_3280w_bright_02.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_15d-x_3280w_bright_02.png";

    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_st-landmarks_rand_1st_3280w_bright_04.png";
    const std::string kUnknown_DegreeBallFileName_00 = k"test_ball_spin_st-landmarks_rand_2nd_3280w_bright_04.png";

    const std::string k0_DegreeBallFileName_00 = "test_pos_2592w_BASE6off_22Dist_00inz_00degx_00iny_00.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_pos_2592w_6off_22Dist_10inz_30degx_.75iny_00.png";

    const std::string k0_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_00d_2592w_bright_00.png";
    const std::string kUnknown_DegreeBallFileName_00 = "test_ball_spin_strong_landmarks_45d_2592w_bright_00.png";
   */

    const std::string k0_DegreeBallFileName_00 = "strobed_spin_test_0z_ctr_02.png";
    const std::string kUnknown_DegreeBallFileName_00 = "strobed_spin_test_30z_-30x_ctr_02.png";
    // const std::string kUnknown_DegreeBallFileName_00 = "loc_test_20_degree_right_strobed.png";
    // NEEDS TO BE CORRECTED FOR EACH TEST -  Assume only 1 camera for now, so all deltas are 0
    // In meters
    std::vector<cv::Vec3d> camera_positions_from_origin = std::vector<cv::Vec3d>({ GolfSimCamera::kCamera1PositionsFromExpectedBallMeters, GolfSimCamera::kCamera2PositionsFromExpectedBallMeters });


    cv::Mat ball1ImgGray;
    cv::Mat ball2ImgGray;
    cv::Mat ball1ImgColor;
    cv::Mat ball2ImgColor;

    CameraHardware::CameraModel  camera_2_model = GolfSimCamera::kSystemSlot1CameraType;
    CameraHardware::LensType  camera_2_lens_type = GolfSimCamera::kSystemSlot1LensType;
    CameraHardware::CameraOrientation camera_orientation = CameraHardware::CameraOrientation::kUpsideUp;


    if (!GsAutomatedTesting::ReadTestImages(k0_DegreeBallFileName_00, kUnknown_DegreeBallFileName_00, ball1ImgGray, ball2ImgGray, ball1ImgColor, ball2ImgColor, camera_2_model, false /*No Undistort*/)) {
        GS_LOG_TRACE_MSG(trace, "Failed to read valid images.");
        return false;
    }

    // Get the ball data.  We will calibrate based on the first ball and then get the second one
    // using that calibrated data from the first ball.

    GolfSimCamera c;
    c.camera_hardware_.init_camera_parameters(GsCameraNumber::kGsCamera1, camera_2_model, camera_2_lens_type, camera_orientation);

    GolfBall ball1, ball2;

    c.camera_hardware_.firstCannedImageFileName = kBaseTestDir + k0_DegreeBallFileName_00;
    c.camera_hardware_.firstCannedImage = ball1ImgColor;

    cv::Vec2i expectedBallCenter = cv::Vec2i(1456 / 3, 1088 / 2);

    if (GolfSimOptions::GetCommandLineOptions().search_center_x_ > 0) {
        expectedBallCenter[0] = GolfSimOptions::GetCommandLineOptions().search_center_x_;
    }

    if (GolfSimOptions::GetCommandLineOptions().search_center_y_ > 0) {
        expectedBallCenter[1] = GolfSimOptions::GetCommandLineOptions().search_center_y_;
    }


    bool success = c.GetCalibratedBall(c, ball1ImgColor, ball1, expectedBallCenter);

    if (!success) {
        GS_LOG_TRACE_MSG(trace, "Failed to GetCalibratedBall.");
        return false;
    }
    c.camera_hardware_.firstCannedImageFileName = kBaseTestDir + k0_DegreeBallFileName_00;
    c.camera_hardware_.secondCannedImageFileName = kBaseTestDir + kUnknown_DegreeBallFileName_00;
    c.camera_hardware_.firstCannedImage = ball1ImgColor;
    c.camera_hardware_.secondCannedImage = ball2ImgColor;

    success = c.GetCurrentBallLocation(c, ball2ImgColor, ball1, ball2);

    if (!success) {
        GS_LOG_TRACE_MSG(trace, "Could not find 2nd ball");
        return false;
    }

    boost::timer::cpu_timer timer1;

    cv::Vec3d rotationResults = BallImageProc::GetBallRotation(ball1ImgGray, ball1, ball2ImgGray, ball2);

    timer1.stop();
    boost::timer::cpu_times times = timer1.elapsed();
    std::cout << "BallImageProc::GetBallRotation: ";
    std::cout << std::fixed << std::setprecision(8)
        << times.wall / 1.0e9 << "s wall, "
        << times.user / 1.0e9 << "s user + "
        << times.system / 1.0e9 << "s system.\n";

    // TBD - Now implemented in the GetBallRotation() function.  See how the original image would look if rotated as the GetBallRotation function calculated

    std::string s = "Ball Rotation (degrees):  X: " + std::to_string(rotationResults[0]) + "\tY: " + std::to_string(rotationResults[1]) + "\tZ: " + std::to_string(rotationResults[2]) + "\n";

    return true;
}



bool TestSpin() {

    GolfBall ball1;
    GolfBall ball2;
    cv::Mat img1;
    cv::Mat img2;

    GS_LOG_MSG(info, "TestSpin is in process.");
    GS_LOG_TRACE_MSG(trace, "Please position the ball for a first image and hit any key.");

    int keyPressed = cv::waitKey(0) & 0xFF;

#ifdef __unix__

    // Find the first ball.  This will cause a pause to view the image
    // that will allow the user to reposition the ball for a second time
    if (!CheckForBall(ball1, img1)) {
        GS_LOG_TRACE_MSG(trace, "Failed to CheckForBall.");
        return false;
    }

    GS_LOG_TRACE_MSG(trace, "Position the ball for a second image and hit any key.");

    if (!CheckForBall(ball2, img2)) {
        GS_LOG_TRACE_MSG(trace, "Failed to CheckForBall.");
        return false;
    }

    LoggingTools::LogImage("test_spin_img_ball1", img1, std::vector < cv::Point >{}, true);
    LoggingTools::LogImage("test_spin_img_ball2", img2, std::vector < cv::Point >{}, true);

    cv::Mat grayImage1;
    cv::Mat grayImage2;
    cv::cvtColor(img1, grayImage1, cv::COLOR_BGR2GRAY);
    cv::cvtColor(img2, grayImage2, cv::COLOR_BGR2GRAY);

    cv::Vec3d rotationResults = BallImageProc::GetBallRotation(grayImage1, ball1, grayImage2, ball2);
#endif

    return true;
}

bool testAnalyzeStrobedBalls() {

    // Have to call this here because we are not starting the FSM, but need (simulated) pulse information
    PulseStrobe::InitGPIOSystem();

    std::string kTwoImageTestTeedBallImage;
    std::string kTwoImageTestStrobedImage;
    std::string kTwoImageTestPreImage;

    GolfSimConfiguration::SetConstant("gs_config.testing.kTwoImageTestTeedBallImage", kTwoImageTestTeedBallImage);
    GolfSimConfiguration::SetConstant("gs_config.testing.kTwoImageTestStrobedBallImage", kTwoImageTestStrobedImage);
    GolfSimConfiguration::SetConstant("gs_config.testing.kTwoImageTestPreImage", kTwoImageTestPreImage);

    const std::string kTestCamImageFileName_00 = kTwoImageTestTeedBallImage;

    const std::string kTestCam2StrobedmageFileName = kTwoImageTestStrobedImage;

    cv::Mat ball1ImgGray;
    cv::Mat ball2ImgGray;
    cv::Mat ball1ImgColor;
    cv::Mat ball2ImgColor;

    const GsCameraNumber camera_number = GolfSimOptions::GetCommandLineOptions().GetCameraNumber();
    const CameraHardware::CameraModel camera_model = GolfSimCamera::kSystemSlot1CameraType;

    if (!GsAutomatedTesting::ReadTestImages(kTestCamImageFileName_00, kTestCam2StrobedmageFileName, ball1ImgGray, ball2ImgGray, ball1ImgColor, ball2ImgColor, camera_model, false /*No Undistort*/)) {
        GS_LOG_TRACE_MSG(trace, "Failed to read valid images.");
        return false;
    }

    cv::Mat camera2_pre_image_color;
    /****  NO LONGER USED
    // Also read the test  pre-image
    std::string preImageFileName = kBaseTestDir + kTwoImageTestPreImage;

    GS_LOG_TRACE_MSG(trace, "Pre Image1: " + preImageFileName);

    camera2_pre_image_color = cv::imread(preImageFileName, cv::IMREAD_COLOR);

    if (camera2_pre_image_color.empty()) {
        return false;
    }
    ***/

    GolfBall result_ball;
    cv::Vec3d rotation_results;
    cv::Mat exposures_image;
    std::vector<GolfBall> exposure_balls;

    if (!GolfSimCamera::ProcessReceivedCam2Image(ball1ImgColor,
                                                 ball2ImgColor,
                                                 camera2_pre_image_color,
                                                 result_ball,
                                                 rotation_results,
                                                 exposures_image,
                                                 exposure_balls)) {
        GS_LOG_MSG(error, "Failed ProcessReceivedCam2Image.");
        return false;
    }

#ifdef __unix__  // Ignore in Windows environment
    GsUISystem::SaveWebserverImage("kCameraXBallLocation_", exposures_image, exposure_balls);
#endif
    GsResults results(result_ball);
    GS_LOG_TRACE_MSG(trace, "Results are: " + results.Format());

    PulseStrobe::DeinitGPIOSystem();

    return true;
}




bool test_strobed_balls_detection() {

    const std::string kCam1BallOnTee = "test_strobe_spin_0_0_0.png";
    const std::string kCam2BallInFlight = "test_strobe_spin_0_0_45.png";


    cv::Mat ball1ImgGray;
    cv::Mat ball2ImgGray;
    cv::Mat ball1ImgColor;
    cv::Mat ball2ImgColor;

    const CameraHardware::CameraModel camera_model = GolfSimCamera::kSystemSlot1CameraType;

    if (!GsAutomatedTesting::ReadTestImages(kCam1BallOnTee, kCam2BallInFlight, ball1ImgGray, ball2ImgGray, ball1ImgColor, ball2ImgColor, camera_model)) {
        GS_LOG_MSG(error, "Failed to read valid images.");
        return false;
    }

    BallImageProc *ip = BallImageProc::get_ball_image_processor();

    ip->image_name_ = kBaseTestDir + kCam1BallOnTee;

    GolfSimCamera c;
    //get camera operational and make sure working correctly
    c.camera_hardware_.camera_model_ = camera_model;

    GolfBall ball1, ball2;

    c.camera_hardware_.firstCannedImageFileName = kBaseTestDir + kCam1BallOnTee;
    c.camera_hardware_.firstCannedImage = ball1ImgColor;
    c.camera_hardware_.secondCannedImageFileName = kBaseTestDir + kCam2BallInFlight;
    c.camera_hardware_.secondCannedImage = ball2ImgColor;
    CameraHardware::CameraModel  camera_1_model = GolfSimCamera::kSystemSlot1CameraType;
    CameraHardware::LensType  camera_2_lens_type = GolfSimCamera::kSystemSlot1LensType;
    CameraHardware::CameraOrientation camera_2_orientation = CameraHardware::CameraOrientation::kUpsideUp;


    c.camera_hardware_.init_camera_parameters(GsCameraNumber::kGsCamera1, camera_1_model, camera_2_lens_type, camera_2_orientation);

    std::vector<cv::Vec3d> camera_positions_from_origin = std::vector<cv::Vec3d>({ GolfSimCamera::kCamera1PositionsFromExpectedBallMeters, GolfSimCamera::kCamera2PositionsFromExpectedBallMeters });

    cv::Vec2i expectedBallCenter = cv::Vec2i(1456 / 2, 1088 / 2);

    if (GolfSimOptions::GetCommandLineOptions().search_center_x_ > 0) {
        expectedBallCenter[0] = GolfSimOptions::GetCommandLineOptions().search_center_x_;
    }

    if (GolfSimOptions::GetCommandLineOptions().search_center_y_ > 0) {
        expectedBallCenter[1] = GolfSimOptions::GetCommandLineOptions().search_center_y_;
    }

    bool success = c.GetCalibratedBall(c, ball1ImgColor, ball1, expectedBallCenter );

    if (!success) {
        GS_LOG_MSG(error, "Failed to determine first ball.");
        return false;
    }

    success = c.GetCurrentBallLocation(c, ball2ImgColor, ball1, ball2);

    if (!success) {
        GS_LOG_MSG(error, "Failed to determine second ball.");
        return false;
    }


    boost::timer::cpu_timer timer1;

    cv::Vec3d rotationResults = BallImageProc::GetBallRotation(ball1ImgGray, ball1, ball2ImgGray, ball2);

    timer1.stop();
    boost::timer::cpu_times times = timer1.elapsed();
    std::cout << "BallImageProc::GetBallRotation: ";
    std::cout << std::fixed << std::setprecision(8)
        << times.wall / 1.0e9 << "s wall, "
        << times.user / 1.0e9 << "s user + "
        << times.system / 1.0e9 << "s system.\n";

    // TBD - Now implemented in the GetBallRotation() function.  See how the original image would look if rotated as the GetBallRotation function calculated

    std::string s = "Ball Rotation (degrees):  X: " + std::to_string(rotationResults[0]) + "\tY: " + std::to_string(rotationResults[1]) + "\tZ: " + std::to_string(rotationResults[2]) + "\n";


    return true;
}


bool test_hit_trigger() {

    GolfBall ball;

    //get camera operational and make sure working correctly
    GolfSimCamera c;
    c.camera_hardware_.camera_model_ = CameraHardware::CameraModel::PiCam2;
    c.camera_hardware_.camera_orientation_ = CameraHardware::CameraOrientation::kUpsideUp;

    cv::Mat ball1ImgColor;
    cv::Mat ball2ImgColor;

    const std::string kStationaryBallFileName_00 = kBaseTestDir + "move_test_ball_present_2592w_00.png";
    const std::string kStationaryBallFileName_01 = kBaseTestDir + "move_test_ball_present_2592w_01.png";
    const std::string kPreHitCloseBallFileName_00 = kBaseTestDir + "move_test_ball_and_club_present_2592w_00.png";
    const std::string kPostHitBallGoneFileName_00 = kBaseTestDir + "move_test_no_ball_present_2592w_00.png";

    ball1ImgColor = cv::imread(kStationaryBallFileName_00, cv::IMREAD_COLOR);
    ball2ImgColor = cv::imread(kStationaryBallFileName_01, cv::IMREAD_COLOR);

    cv::Mat ball1Img;
    cv::Mat ball2Img;
    ball1Img = GsAutomatedTesting::UndistortImage(ball1ImgColor, c.camera_hardware_.camera_model_, c.camera_hardware_.lens_type_, c.camera_hardware_.camera_orientation_);
    ball2Img = GsAutomatedTesting::UndistortImage(ball2ImgColor, c.camera_hardware_.camera_model_, c.camera_hardware_.lens_type_, c.camera_hardware_.camera_orientation_);

    c.camera_hardware_.resolution_x_ = ball1Img.cols;
    c.camera_hardware_.resolution_y_ = ball1Img.rows;
    c.camera_hardware_.resolution_x_override_ = ball1Img.cols;
    c.camera_hardware_.resolution_y_override_ = ball1Img.rows;
    c.camera_hardware_.firstCannedImageFileName = kBaseTestDir + kStationaryBallFileName_00;
    c.camera_hardware_.secondCannedImageFileName = kBaseTestDir + kStationaryBallFileName_01;
    c.camera_hardware_.firstCannedImage = ball1Img;
    c.camera_hardware_.secondCannedImage = ball2Img;
    c.camera_hardware_.init_camera_parameters(GsCameraNumber::kGsCamera1, c.camera_hardware_.camera_model_, c.camera_hardware_.lens_type_, c.camera_hardware_.camera_orientation_);


    if (!c.prepareToTakePhoto()) {
        GS_LOG_MSG(error, "Cannot prepare camera for photos");
        return false;
    }


    std::vector<cv::Vec3d> camera_positions_from_origin = std::vector<cv::Vec3d>({ GolfSimCamera::kCamera1PositionsFromExpectedBallMeters, GolfSimCamera::kCamera2PositionsFromExpectedBallMeters });
    cv::Vec2i expectedBallCenter = cv::Vec2i(1300, 1000);

    GS_LOG_TRACE_MSG(trace, "Looking for ball on tee");
    bool success = false;
    bool timedOut = false;
    cv::Mat img;

    while (!success && !timedOut)
    {
        img = c.camera_hardware_.take_photo();

        if (img.empty()) {
            GS_LOG_MSG(error, "Could not take picture!");
            return false;
        }

        success = c.GetCalibratedBall(c, img, ball, expectedBallCenter);
        GS_LOG_TRACE_MSG(trace, ".");
    }

    if (!success) {
        LoggingTools::Warning("Could not find the first ball to calibrate!");
        return false;
    }

    GS_LOG_TRACE_MSG(trace, "Found ball" + ball.Format());

    cv::Mat result_image;

    //    ball.ball_circle_ = GsCircle{ (float)ball.x(), (float)ball.y(), (float)ball.measured_radius_pixels_ };

        // TBD - override the camera hardware based on the image we find
    if (BallImageProc::WaitForBallMovement(c, result_image, ball, 200)) {
        GS_LOG_TRACE_MSG(trace, "wait_for_movement returned True");
        LoggingTools::DebugShowImage("First image with movement", result_image);
    }
    else {
        GS_LOG_TRACE_MSG(trace, "wait_for_movement returned False");
    }

    return true;
}

bool TestBallDeltaCalculations() {
    // Setup a couple of test balls in specific locations.  Each ball needs the same information it would have if
    // the GolfSimCamera::ComputeXyzDistanceFromOrthoCamPerspective function had been called on it
    GolfBall ball1, ball2;

    ball1.quality_ranking = 0;
    ball1.ball_circle_[0] = 934.5;
    ball1.set_x(ball1.ball_circle_[0]);
    ball1.ball_circle_[1] = 424;
    ball1.set_y(ball1.ball_circle_[1]);
    ball1.ball_circle_[2] = 50;
    ball1.measured_radius_pixels_ = ball1.ball_circle_[2];
    ball1.distance_to_z_plane_from_lens_ = 0.761;
    ball1.distances_ortho_camera_perspective_[0] = -0.514;
    ball1.distances_ortho_camera_perspective_[1] = -0.284;
    ball1.distances_ortho_camera_perspective_[2] = 0.485;
    ball1.angles_camera_ortho_perspective_[0] = -46.687;
    ball1.angles_camera_ortho_perspective_[1] = -30.357;

    ball2.quality_ranking = 1;
    ball2.ball_circle_[0] = 741.5;
    ball2.set_x(ball2.ball_circle_[0]);
    ball2.ball_circle_[1] = 501;
    ball2.set_y(ball2.ball_circle_[1]);
    ball2.ball_circle_[2] = 93.5;
    ball2.measured_radius_pixels_ = ball2.ball_circle_[2];
    ball2.distance_to_z_plane_from_lens_ = 0.411;
    ball2.distances_ortho_camera_perspective_[0] = 0.003;
    ball2.distances_ortho_camera_perspective_[1] = 0.084;
    ball2.distances_ortho_camera_perspective_[2] = 0.402;
    ball2.angles_camera_ortho_perspective_[0] = 2.578;
    ball2.angles_camera_ortho_perspective_[1] = 11.262;


    // Test the position and angle delta functions
    GS_LOG_TRACE_MSG(trace, "GolfSimCamera::ComputeBallDeltas - ball1 is:\n" + ball1.Format());
    GS_LOG_TRACE_MSG(trace, "GolfSimCamera::ComputeBallDeltas - ball2 is:\n" + ball2.Format());

    // At this point, we know the distances and angles of each ball relative to the camera
    // Next, find the delta differences in distance and angles as between the two balls
    // The remaining code is pretty much just the ComputeBallDeltas code
    GolfSimCamera c;

    if (!c.ComputeXyzDeltaDistances(ball1, ball2, ball2.position_deltas_ball_perspective_, ball2.distance_deltas_camera_perspective_)) {
        GS_LOG_MSG(error, "Could not calculate ComputeXyzDeltaDistances");
        return false;
    }


    // If the images were taken by different cameras at some distance from each other, we will account for that here
    // For example, if the second camera is to the right of the first (looking at the ball), then that right-direction
    // distance on the X axis should be added to the distance delta in the X-axis of the ball.

    ball2.distance_deltas_camera_perspective_ += GolfSimCamera::kCamera2OffsetFromCamera1OriginMeters;
    ball2.position_deltas_ball_perspective_[0] += GolfSimCamera::kCamera2OffsetFromCamera1OriginMeters[2];
    ball2.position_deltas_ball_perspective_[1] += GolfSimCamera::kCamera2OffsetFromCamera1OriginMeters[1];
    ball2.position_deltas_ball_perspective_[2] += GolfSimCamera::kCamera2OffsetFromCamera1OriginMeters[0];

    if (!c.getXYDeltaAnglesBallPerspective(ball2.position_deltas_ball_perspective_, ball2.angles_ball_perspective_)) {
        GS_LOG_MSG(error, "Could not calculate getXYDeltaAnglesBallPerspective");
        return false;
    }


    GS_LOG_TRACE_MSG(trace, "Calculated X,Y angles (ball perspective) (in degrees) are: " + std::to_string(ball2.angles_ball_perspective_[0]) + ", " +
        std::to_string(ball2.angles_ball_perspective_[1]));

    GS_LOG_TRACE_MSG(trace, "Calculated DELTA X,Y, Z distances (ball perspective) are: " + std::to_string(ball2.position_deltas_ball_perspective_[0]) + ", " +
        std::to_string(ball2.position_deltas_ball_perspective_[1]) + ", " + std::to_string(ball2.position_deltas_ball_perspective_[2]));

    GS_LOG_TRACE_MSG(trace, "Calculated currentDistance is: " + std::to_string(ball2.distance_to_z_plane_from_lens_) + " meters = " +
        std::to_string(12 * CvUtils::MetersToFeet(ball2.distance_to_z_plane_from_lens_)) + " inches from the lens.");

    return true;
}


static_assert(std::atomic<bool>::is_always_lock_free);
void signal_handler(int) {
    GolfSimGlobals::golf_sim_running_.store(false, std::memory_order_relaxed);
}

void setup_signal_handlers() {
#ifdef __unix__
    struct sigaction sa;
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    sigaction(SIGQUIT, &sa, nullptr);
    
    GS_LOG_MSG(info, "Signal handlers installed for clean shutdown");
#endif
}

#ifdef __unix__
static void RunBoardV4StillCapture() {
    using namespace golf_sim::v4;
    const char* lock_env = std::getenv("PITRAC_CAMERA_LOCK_PATH");
    const std::string lock_path = (lock_env && *lock_env) ? lock_env : "/run/pitrac-camera/camera.lock";
    BoardV4SessionConfig scfg{};
    (void)LoadBoardV4SessionConfigFromJson(GolfSimConfiguration::GetRawConfigJson(), scfg);
    if (const char* swap_env = std::getenv("PITRAC_V4_SWAP_CAMERAS"); swap_env && *swap_env) {
        scfg.swap_cameras = !(*swap_env == '0' || *swap_env == 'f' || *swap_env == 'F');
    }
    V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path);
    PhysicalCameraWitness cam0{}, cam1{};
    std::string err;
    if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, scfg.swap_cameras)) {
        GS_LOG_MSG(error, "Board v4 Mira220 discovery failed: " + err);
        run_exit_code = 1;
        return;
    }
    if (!backend.OpenAndCommission(cam0, cam1, err) ||
        !backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, 8000, 0, err)) {
        GS_LOG_MSG(error, "Board v4 Mira220 still capture init failed: " + err);
        run_exit_code = 1;
        return;
    }
    RawFrame frame{};
    const bool ok = backend.PollAndDequeue(CameraRole::kCam0, 2000, frame);
    backend.Close();
    if (!ok || !frame.valid || frame.bytes_per_line < frame.width ||
        frame.data.size() < static_cast<size_t>(frame.bytes_per_line) * static_cast<size_t>(frame.height)) {
        GS_LOG_MSG(error, "Board v4 Mira220 still capture dequeue failed: " + frame.error);
        run_exit_code = 1;
        return;
    }
    cv::Mat img(static_cast<int>(frame.height), static_cast<int>(frame.width), CV_8UC1,
                frame.data.data(), static_cast<size_t>(frame.bytes_per_line));
    std::string save_file = GolfSimOptions::GetCommandLineOptions().output_filename_;
    if (save_file.empty()) save_file = LoggingTools::kDefaultSaveFileName;
    if (!cv::imwrite(save_file, img)) {
        GS_LOG_MSG(error, "Board v4 Mira220 still capture failed writing " + save_file);
        run_exit_code = 1;
        return;
    }
    GS_LOG_MSG(info, "Board v4 native V4L2 Mira220 still saved to " + save_file);
}

static bool QueryCamdStatusRoi(
    uint32_t& roi_h_out,
    uint32_t& cam0_roi_y_out,
    uint32_t& cam1_roi_y_out,
    bool& reached_out,
    std::string& err_out) {
    reached_out = false;
    err_out.clear();
#ifdef __linux__
    const char* camd_env = std::getenv("PITRAC_CAMD_SOCKET");
    const std::string camd_sock = (camd_env && *camd_env) ? camd_env : "/run/pitrac-camd/camd.sock";
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return true;
    struct timeval tv{1, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (camd_sock.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return true;
    }
    std::strncpy(addr.sun_path, camd_sock.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return true;  // camd offline/absent; keep configured defaults
    }
    const std::string req = "{\"op\":\"status\"}\n";
    if (::send(fd, req.data(), req.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(req.size())) {
        ::close(fd);
        return true;
    }
    std::string resp;
    char buf[4096];
    while (resp.size() < 16384u) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
        if (resp.find('\n') != std::string::npos) break;
    }
    ::close(fd);
    if (resp.empty()) return true;  // No camd reply; retain local configuration.
    return golf_sim::v4::LoadCamdStatusRoiFromJson(
        resp, roi_h_out, cam0_roi_y_out, cam1_roi_y_out, reached_out, err_out);
#else
    (void)roi_h_out;
    (void)cam0_roi_y_out;
    (void)cam1_roi_y_out;
    return true;
#endif
}

static void RunBoardV4SessionLoop() {
    using namespace golf_sim::v4;
    // Resolve mode before lease acquisition: even a failed startup must not
    // recreate a live_once reservation through systemd's failure restart.
    BoardV4SessionConfig scfg{};
    const std::string& raw_cfg_json = GolfSimConfiguration::GetRawConfigJson();
    if (!raw_cfg_json.empty() && !LoadBoardV4SessionConfigFromJson(raw_cfg_json, scfg)) {
        GS_LOG_MSG(warning, "Board v4 session config JSON absent or rejected (keeping fail-closed defaults, ready_gate=" +
            std::string(ReadyGateModeName(scfg.ready_gate.EffectiveMode())) + ")");
    }
    if (const char* mode_env = std::getenv("PITRAC_V4_SESSION_MODE"); mode_env && *mode_env) {
        scfg.mode = ParseSessionMode(mode_env);
    }
    const int failure_exit = SessionFailureExitCode(scfg.mode);
    const char* sock_env = std::getenv("PITRAC_BOARDD_SOCKET");
    const std::string sock_path = (sock_env && *sock_env) ? sock_env : "/run/pitrac-boardd/board.sock";
    const char* lock_env = std::getenv("PITRAC_CAMERA_LOCK_PATH");
    const std::string lock_path = (lock_env && *lock_env) ? lock_env : "/run/pitrac-camera/camera.lock";

    UnixSocketBoardClient board(sock_path);
    std::string lease_id;
    std::string err;
    if (!board.AcquireShotSessionLease(lease_id, err)) {
        GS_LOG_MSG(error, "Board v4 FAIL-CLOSED: cannot acquire SHOT_SESSION lease from pitrac-boardd: " + err);
        run_exit_code = failure_exit;
        return;
    }
    GS_LOG_MSG(info, "Board v4 acquired SHOT_SESSION lease " + lease_id + " from pitrac-boardd");

    BoardStatusSnapshot status{};
    if (!board.PollFreshStatus(status) || !status.reachable) {
        GS_LOG_MSG(error, "Board v4 status check failed: " + status.error);
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }
    GS_LOG_MSG(info, "Board v4 fresh status: reachable=" + std::to_string(status.reachable) +
        " fault_code=" + std::to_string(status.fault_code) +
        " can_arm_dry=" + std::to_string(status.can_arm_dry) +
        " can_arm_live=" + std::to_string(status.can_arm_live));

    if (!scfg.ready_gate.ApplyEnvironment(std::getenv("PITRAC_V4_READY_GATE"),
                                          std::getenv("PITRAC_V4_REQUIRE_READY_BALL"))) {
        GS_LOG_MSG(error, "Board v4 invalid ready gate environment override; failing closed to p6_required");
    }
    const char* gain_env = std::getenv("PITRAC_V4_SHOT_GAIN");
    if (gain_env && *gain_env) {
        const long g = std::strtol(gain_env, nullptr, 10);
        if (g >= 0 && g <= 8) scfg.shot_analogue_gain = static_cast<uint32_t>(g);
    }
    const char* swap_env = std::getenv("PITRAC_V4_SWAP_CAMERAS");
    if (swap_env && *swap_env) {
        scfg.swap_cameras = !(*swap_env == '0' || *swap_env == 'f' || *swap_env == 'F');
    }
    const char* cam0_height_env = std::getenv("PITRAC_V4_CAM0_HEIGHT_ABOVE_MAT_M");
    if (cam0_height_env && *cam0_height_env) {
        if (scfg.ready_gate.ApplyCam0HeightEnvironment(cam0_height_env)) {
            GS_LOG_MSG(info, "Board v4 cam0_height_above_mat_m env override: " +
                std::to_string(scfg.ready_gate.cam0_height_above_mat_m) + " m");
        } else {
            GS_LOG_MSG(warning, "Board v4 ignoring invalid PITRAC_V4_CAM0_HEIGHT_ABOVE_MAT_M='" +
                std::string(cam0_height_env) + "' (expected finite meters in [0.005, 0.50]); keeping " +
                std::to_string(scfg.ready_gate.cam0_height_above_mat_m) + " m");
        }
    }

    const char* env_roi_h = std::getenv("PITRAC_V4_ROI_HEIGHT");
    const char* env_cam0_y = std::getenv("PITRAC_V4_CAM0_ROI_Y");
    const char* env_cam1_y = std::getenv("PITRAC_V4_CAM1_ROI_Y");
    uint32_t active_roi_h = kMira220Height;
    uint32_t active_cam0_roi_y = 0u;
    uint32_t active_cam1_roi_y = 0u;
    if (!ResolveBoardV4VerticalRoi(
            GetActiveHardwareProfile(), env_roi_h, env_cam0_y, env_cam1_y,
            active_roi_h, active_cam0_roi_y, active_cam1_roi_y, err)) {
        GS_LOG_MSG(error, "Board v4 vertical ROI configuration failed closed: " + err);
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }
    // An explicit full-frame setting must also win over a stale daemon.
    if (!env_roi_h && !env_cam0_y && !env_cam1_y && !GetActiveHardwareProfile().roi_configured) {
        bool camd_reached = false;
        std::string camd_roi_err;
        if (!QueryCamdStatusRoi(active_roi_h, active_cam0_roi_y, active_cam1_roi_y, camd_reached, camd_roi_err)) {
            GS_LOG_MSG(error, "Board v4 pitrac-camd reported invalid vertical ROI (fail-closed): " + camd_roi_err);
            (void)board.ReleaseShotSessionLease(lease_id, err);
            run_exit_code = failure_exit;
            return;
        }
        if (camd_reached && (active_roi_h != kMira220Height || active_cam0_roi_y != 0u || active_cam1_roi_y != 0u)) {
            GS_LOG_MSG(info, "Board v4 adopted active vertical ROI from pitrac-camd status: roi_h=" +
                std::to_string(active_roi_h) + " cam0_roi_y=" + std::to_string(active_cam0_roi_y) +
                " cam1_roi_y=" + std::to_string(active_cam1_roi_y));
        }
    }

    V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path);
    if (!backend.SetVerticalRoi(active_cam0_roi_y, active_cam1_roi_y, active_roi_h, &err)) {
        GS_LOG_MSG(error, "Board v4 V4L2Mira220Backend::SetVerticalRoi failed closed: " + err);
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }
    PhysicalCameraWitness cam0{}, cam1{};
    if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, scfg.swap_cameras)) {
        GS_LOG_MSG(error, "Board v4 dual-Mira220 discovery failed: " + err);
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }
    GS_LOG_MSG(info, "Board v4 discovered CAM0=" + cam0.video_device + " (bus " + std::to_string(cam0.i2c_bus) +
        "), CAM1=" + cam1.video_device + " (bus " + std::to_string(cam1.i2c_bus) +
        "), swap_cameras=" + std::to_string(scfg.swap_cameras ? 1 : 0));

    if (!backend.OpenAndCommission(cam0, cam1, err)) {
        GS_LOG_MSG(error, "Board v4 camera commissioning failed: " + err);
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }

    backend.SetShotAnalogueGain(scfg.shot_analogue_gain);
    // Always retain tight Y12P RAW12 whenever native 12-bit shot capture is active so
    // ball circle refinement and spin surface preprocessing operate on unclipped linear DN,
    // even when lossless dataset archival is off.
    backend.SetRetainRaw12(scfg.shot_analogue_gain >= 2u);
    // The controller polls play mode between idle slices, never mid-burst.
    scfg.joiner_cfg.max_idle_wait_ms = scfg.play_mode_poll_interval_ms;
    scfg.post_live_shot_rearm_cooldown_ms = 2000;
    const char* cooldown_env = std::getenv("PITRAC_V4_POST_LIVE_COOLDOWN_MS");
    if (cooldown_env && *cooldown_env) {
        const long cd = std::strtol(cooldown_env, nullptr, 10);
        if (cd >= 0 && cd <= 10000) scfg.post_live_shot_rearm_cooldown_ms = static_cast<int64_t>(cd);
    }
    if (scfg.session_id.empty()) {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        scfg.session_id = (lease_id.empty() ? std::string("lm") : ("lm-" + lease_id)) + "-" + std::to_string(now_ms);
    }

    // Load validated Board v4 intrinsics & stereo/world calibration fail-closed, then
    // cross-check discovered physical CAM0/CAM1 witnesses before enabling registered metrics.
    StereoRigCalibration rig{};
    const BoardV4CalibrationLoadStatus cal_status = LoadBoardV4CalibrationFromJson(raw_cfg_json, rig);
    std::string witness_err;
    if (!VerifyAndApplyPhysicalWitnesses(cal_status, cam0, cam1, rig, witness_err)) {
        GS_LOG_MSG(error, "Board v4 calibration physical witness mismatch — disabling registered metrics fail-closed: " +
            witness_err);
    }
    GS_LOG_MSG(info, "Board v4 calibration load: " + cal_status.summary +
        " (cam0_valid=" + std::to_string(rig.cam0.validated) +
        " cam1_valid=" + std::to_string(rig.cam1.validated) +
        " world_reg=" + std::to_string(rig.world_registered) +
        " session_mode=" + std::string(SessionModeName(scfg.mode)) +
        " ready_gate=" + std::string(ReadyGateModeName(scfg.ready_gate.EffectiveMode())) +
        " require_ready_ball=" + std::to_string(scfg.ready_gate.IsP6Required()) +
        " min_behind_sheet_m=" + std::to_string(scfg.ready_gate.min_behind_sheet_m) +
        " shot_gain=" + std::to_string(scfg.shot_analogue_gain) +
        " sheet_x_px=" + std::to_string(scfg.ready_gate.sheet_x_boundary_px) + ")");

    const char* dataset_dir_env = std::getenv("PITRAC_V4_DATASET_DIR");
    std::string dataset_dir = (dataset_dir_env && *dataset_dir_env) ? dataset_dir_env : "";
    const char* dataset_tag_env = std::getenv("PITRAC_V4_DATASET_TAG");
    const std::string dataset_tag = (dataset_tag_env && *dataset_tag_env) ? dataset_tag_env : "";
    RigSnapshotRef dataset_rig_ref{};
    bool dataset_archive_active = false;
    if (!dataset_dir.empty()) {
        std::string rig_err;
        if (WriteRigSnapshotFile(dataset_dir, rig, cam0, cam1, cal_status, dataset_rig_ref, rig_err)) {
            dataset_archive_active = true;
            GS_LOG_MSG(info, "Board v4 lossless dataset archive ENABLED: dir=" + dataset_dir +
                (dataset_tag.empty() ? "" : (" tag=" + dataset_tag)) +
                " rig=" + dataset_rig_ref.abs_path +
                " sha256=" + dataset_rig_ref.sha256.substr(0, 16) +
                " shot_gain=" + std::to_string(scfg.shot_analogue_gain));
            if (scfg.shot_analogue_gain <= 1u) {
                GS_LOG_MSG(info, "Board v4 dataset archive note: shot_analogue_gain<=1 uses native RAW8 "
                    "(only lossless .pgm + meta.json will be saved; set PITRAC_V4_SHOT_GAIN=4 or 8 for 12-bit .raw12)");
            }
        } else {
            // Fail closed: never archive shots without a verified immutable rig snapshot!
            // Keep retain_raw12 active for vision whenever native Y12P capture is enabled.
            dataset_dir.clear();
            GS_LOG_MSG(error, "Board v4 dataset archive DISABLED fail-closed (rig snapshot verification/write failed): " +
                rig_err);
        }
    }

    // Apply vertical ROI shift strictly to the in-memory runtime rig AFTER writing the
    // immutable raw [1600, 1400] rig snapshot so stored rig.json and rig_sha256 never change.
    {
        std::string roi_rig_err;
        if (!ApplyRoiToRigCalibration(
                rig,
                backend.ActiveRoiY(CameraRole::kCam0), backend.ActiveHeight(),
                backend.ActiveRoiY(CameraRole::kCam1), backend.ActiveHeight(),
                &roi_rig_err)) {
            GS_LOG_MSG(error, "Board v4 ApplyRoiToRigCalibration failed closed: " + roi_rig_err);
            backend.Close();
            (void)board.ReleaseShotSessionLease(lease_id, err);
            run_exit_code = failure_exit;
            return;
        }
        if (backend.ActiveHeight() != kMira220Height ||
            backend.ActiveRoiY(CameraRole::kCam0) != 0u ||
            backend.ActiveRoiY(CameraRole::kCam1) != 0u) {
            GS_LOG_MSG(info, "Board v4 active vertical ROI applied to runtime rig: H=" +
                std::to_string(backend.ActiveHeight()) +
                " cam0_roi_y=" + std::to_string(backend.ActiveRoiY(CameraRole::kCam0)) +
                " cam1_roi_y=" + std::to_string(backend.ActiveRoiY(CameraRole::kCam1)));
        }
    }

    // Parse PITRAC_V4_DETECTOR_MODE (hybrid|classical|yolo; default hybrid) and
    // PITRAC_V4_SPIN_BACKEND (zero_ml|spincnn; default zero_ml — lazy SpinCNN opt-in).
    std::string detector_mode_str = "hybrid";
    if (const char* det_env = std::getenv("PITRAC_V4_DETECTOR_MODE"); det_env && *det_env) {
        std::string v(det_env);
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (v == "hybrid" || v == "classical" || v == "yolo") {
            detector_mode_str = v;
        } else {
            GS_LOG_MSG(warning, "Unknown PITRAC_V4_DETECTOR_MODE=" + v + "; defaulting to hybrid");
        }
    } else if (const char* classical_bg_env = std::getenv("PITRAC_V4_CLASSICAL_BG");
               classical_bg_env && (*classical_bg_env == '0' || *classical_bg_env == 'f' || *classical_bg_env == 'F')) {
        detector_mode_str = "yolo";
    }
    scfg.pipeline_cfg.detector_mode =
        (detector_mode_str == "yolo") ? DetectorMode::kYolo
      : (detector_mode_str == "classical") ? DetectorMode::kClassical
      : DetectorMode::kHybrid;
    scfg.pipeline_cfg.enable_classical_strobe_bg = (detector_mode_str != "yolo");

    std::string spin_backend_str = "zero_ml";
    if (const char* sb_env = std::getenv("PITRAC_V4_SPIN_BACKEND"); sb_env && *sb_env) {
        std::string v(sb_env);
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (v == "zero_ml" || v == "spincnn") {
            spin_backend_str = v;
        } else {
            GS_LOG_MSG(warning, "Unknown PITRAC_V4_SPIN_BACKEND=" + v + "; defaulting to zero_ml");
        }
    }
    const bool want_spincnn = (spin_backend_str == "spincnn");
    scfg.pipeline_cfg.spin_backend = want_spincnn ? SpinBackend::kSpinCnn : SpinBackend::kZeroMl;

    // Initialize YOLO26 ball detector (1x4 serial NCNN; A1d verified faster & -63 MB RSS vs 2x2).
    // SpinPredictor is strictly lazy-loaded ONLY when PITRAC_V4_SPIN_BACKEND=spincnn!
    std::unique_ptr<NCNNDetector> detector;
    std::unique_ptr<SpinPredictor> spin_predictor;
    std::unique_ptr<SpinPredictor> spin_predictor_cam1;
    const char* par_spin_env = std::getenv("PITRAC_V4_PARALLEL_SPIN");
    bool want_parallel_spin = !(par_spin_env && (*par_spin_env == '0' || *par_spin_env == 'f' || *par_spin_env == 'F'));
    int spin_num_threads = want_parallel_spin ? 2 : 3;
    if (scfg.mode != SessionMode::kStandby) {
        NCNNDetector::Config dcfg{};
        dcfg.param_path = "/etc/pitrac/models/yolo26-ball-detector/best.ncnn.param";
        dcfg.bin_path = "/etc/pitrac/models/yolo26-ball-detector/best.ncnn.bin";
        dcfg.confidence_threshold = 0.45f;
        dcfg.input_width = 736;
        dcfg.input_height = 544;
        dcfg.num_threads = 4;
        dcfg.is_single_class_model = true;
        dcfg.num_classes = 1;
        auto det = std::make_unique<NCNNDetector>(dcfg);
        if (det->Initialize()) {
            detector = std::move(det);
            GS_LOG_MSG(info, "Board v4 YOLO26 NCNN detector (736x544, 1x4 threads) initialized for M4/M5 shot loop");
        } else {
            GS_LOG_MSG(warning, "Board v4 YOLO26 NCNN init failed; running without ML detections");
        }

        if (want_spincnn) {
            SpinPredictor::Config spcfg{};
            spcfg.param_path = "/etc/pitrac/models/spin-predictor/best.ncnn.param";
            spcfg.bin_path = "/etc/pitrac/models/spin-predictor/best.ncnn.bin";
            spcfg.num_threads = spin_num_threads;
            auto sp = std::make_unique<SpinPredictor>(spcfg);
            if (sp->Initialize()) {
                spin_predictor = std::move(sp);
                if (want_parallel_spin) {
                    auto sp1 = std::make_unique<SpinPredictor>(spcfg);
                    if (sp1->Initialize()) {
                        spin_predictor_cam1 = std::move(sp1);
                        GS_LOG_MSG(info, "Board v4 A1d 2x2 parallel CAM0||CAM1 SpinPredictor initialized (+10 MB RSS)");
                    } else {
                        want_parallel_spin = false;
                    }
                }
                if (!spin_predictor_cam1) {
                    GS_LOG_MSG(info, "Board v4 SpinPredictor NCNN model initialized for same-camera spin");
                }
            } else {
                GS_LOG_MSG(warning, "Board v4 SpinPredictor init failed; spin will report UNAVAILABLE");
            }
        } else {
            GS_LOG_MSG(info, "Board v4 Zero-ML 4-ori anisotropic DFT dimple-relief spin backend active (SpinCNN not loaded)");
        }
    }
    scfg.pipeline_cfg.enable_parallel_cam_spin = (want_spincnn && want_parallel_spin && spin_predictor && spin_predictor_cam1);

    if (scfg.shot_analogue_gain >= 2u) {
        // Use native 12-bit Y12P for free-running Ready-for-Hit preview so dim indoor
        // 850 nm tee balls get full black-subtracted linear digital gain for YOLO26.
        scfg.ready_gate.preview_format = CapturePixelFormat::kRaw12P;
    }
    scfg.ready_gate.preview_drain_to_latest = true;
    if (rig.world_registered && rig.cam0.validated) {
        // Use sensor-agnostic 3D physical hitting-zone gate (depth 270..530 mm, diagonal 3D light sheet)
        // whenever calibrated stereo/world geometry is loaded!
        scfg.ready_gate.use_3d_physical_zone = true;
    }

    const std::string img_dir = "/var/lib/pitrac/images";
    std::array<int64_t, 2> last_ready_preview_ms{0, 0};
    double s1_refine_ms_acc = 0.0;
    BoardV4SessionHooks hooks{};
    hooks.take_stage1_refine_ms = [&s1_refine_ms_acc]() -> double {
        const double v = s1_refine_ms_acc;
        s1_refine_ms_acc = 0.0;
        return v;
    };
    hooks.should_stop = []() { return !GolfSimGlobals::golf_sim_running_; };
    hooks.log = [](const std::string& level, const std::string& msg) {
        if (level == "error") {
            GS_LOG_MSG(error, msg);
        } else if (level == "warning") {
            GS_LOG_MSG(warning, msg);
        } else {
            GS_LOG_MSG(info, msg);
        }
    };
    auto detect_yolo = [&detector, &backend, &rig, &scfg, &img_dir, &last_ready_preview_ms, &s1_refine_ms_acc](
        CameraRole role, const RawFrame& frame, const RawFrame* raw_frame, const RawFrame* bg_frame, double bg_scale) {
        std::vector<BallDetection2D> out;
        if (!detector || !frame.valid || frame.data.empty()) {
            return out;
        }
        RawFrame unpacked_storage{};
        const RawFrame* work_frame = &frame;
        if (frame.format == CapturePixelFormat::kRaw12P) {
            std::vector<uint8_t> grey8;
            int ped12 = -1;
            const uint32_t preview_dgain = std::clamp<uint32_t>(scfg.shot_analogue_gain, 4u, 16u);
            if (!V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                    frame.data.data(), frame.width, frame.height, frame.bytes_per_line,
                    preview_dgain, grey8, &ped12)) {
                return out;
            }
            unpacked_storage = frame;
            unpacked_storage.format = CapturePixelFormat::kGrey8;
            unpacked_storage.bytes_per_line = frame.width;
            unpacked_storage.bytes_used = static_cast<uint32_t>(grey8.size());
            unpacked_storage.pedestal12 = ped12;
            unpacked_storage.digital_gain = preview_dgain;
            unpacked_storage.data = std::move(grey8);
            work_frame = &unpacked_storage;
        }
        if (work_frame->bytes_per_line < work_frame->width ||
            work_frame->data.size() < static_cast<size_t>(work_frame->bytes_per_line) * static_cast<size_t>(work_frame->height)) {
            return out;
        }
        cv::Mat gray(static_cast<int>(work_frame->height), static_cast<int>(work_frame->width), CV_8UC1,
                     const_cast<uint8_t*>(work_frame->data.data()), static_cast<size_t>(work_frame->bytes_per_line));
        const CameraOperatingMode cur_mode = backend.GetMode();
        const bool is_preview = (cur_mode == CameraOperatingMode::kFreeRunningPreview ||
                                 cur_mode == CameraOperatingMode::kFreeRunningRaw12Cal);
        const auto raw_boxes = detector->DetectGray(gray);
        std::vector<BallDetection2D> raw_dets;
        raw_dets.reserve(raw_boxes.size());
        for (const auto& d : raw_boxes) {
            BallDetection2D b{};
            b.cx_px = static_cast<double>(d.bbox.x) + 0.5 * static_cast<double>(d.bbox.width);
            b.cy_px = static_cast<double>(d.bbox.y) + 0.5 * static_cast<double>(d.bbox.height);
            b.radius_px = 0.25 * (static_cast<double>(d.bbox.width) + static_cast<double>(d.bbox.height));
            b.confidence = d.confidence;
            raw_dets.push_back(b);
        }
        if (is_preview) {
            out = std::move(raw_dets);
        } else {
            const auto t_s1_0 = std::chrono::steady_clock::now();
            const size_t n_raw = raw_dets.size();
            out.resize(n_raw);
            const CameraIntrinsics* cam_intr = (role == CameraRole::kCam0) ? &rig.cam0 : &rig.cam1;
            const RawFrame& ref_src = raw_frame ? *raw_frame : *work_frame;
#if defined(_OPENMP)
            #pragma omp parallel for schedule(dynamic) if(n_raw >= 2u)
#endif
            for (int bi = 0; bi < static_cast<int>(n_raw); ++bi) {
                const RefinedBallCircle refined =
                    RefineBallCircleSubpixel(ref_src, raw_dets[static_cast<size_t>(bi)], {}, &raw_dets,
                                             cam_intr, bg_frame, bg_scale);
                out[static_cast<size_t>(bi)] = refined.detection;
            }
            s1_refine_ms_acc += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t_s1_0).count();
        }

        // Only write annotated Ready-Zone live preview JPEGs while in free-running preview
        // (zero latency impact on slave-triggered shot captures, zero lease contention with pitrac-camd).
        if (is_preview) {
            const size_t cam_idx = (role == CameraRole::kCam0) ? 0u : 1u;
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now_ms - last_ready_preview_ms[cam_idx] >= 180) {
                last_ready_preview_ms[cam_idx] = now_ms;
                const int W = static_cast<int>(work_frame->width);
                const int H = static_cast<int>(work_frame->height);
                // Display-only gentle p97 contrast lift (never alters YOLO26 input).
                cv::Mat vis_gray = gray;
                std::vector<uint8_t> samp;
                samp.reserve((static_cast<size_t>(H) / 16u + 1u) * (static_cast<size_t>(W) / 16u + 1u));
                for (int y = 0; y < H; y += 16) {
                    const uint8_t* row = gray.ptr<uint8_t>(y);
                    for (int x = 0; x < W; x += 16) samp.push_back(row[x]);
                }
                if (!samp.empty()) {
                    const size_t p05_i = samp.size() / 20u;
                    const size_t p97_i = (samp.size() * 97u) / 100u;
                    std::nth_element(samp.begin(), samp.begin() + p05_i, samp.end());
                    const double lo = static_cast<double>(samp[p05_i]);
                    std::nth_element(samp.begin(), samp.begin() + p97_i, samp.end());
                    const double hi = static_cast<double>(samp[p97_i]);
                    if (hi > lo + 4.0 && hi < 190.0) {
                        const double scale = std::min(5.0, 220.0 / (hi - lo));
                        gray.convertTo(vis_gray, CV_8UC1, scale, -lo * scale);
                    }
                }
                cv::Mat vis;
                cv::cvtColor(vis_gray, vis, cv::COLOR_GRAY2BGR);

                // Draw exact P6 Ready-for-Hit 3D perspective mat trapezoid (when calibrated)
                // or 2D fallback rectangle so what you see matches IsBallInReadyZone3D 1-to-1!
                const auto& rg = scfg.ready_gate;
                std::vector<Vec2d> sheet_seg;
                const std::vector<Vec2d> poly3d = rg.use_3d_physical_zone
                    ? ProjectReadyZoneMatPolygon(role, rig, rg, &sheet_seg)
                    : std::vector<Vec2d>{};

                if (poly3d.size() == 4) {
                    std::vector<cv::Point> pts;
                    pts.reserve(4);
                    for (const auto& p : poly3d) {
                        pts.emplace_back(static_cast<int>(std::lround(p[0])),
                                         static_cast<int>(std::lround(p[1])));
                    }
                    cv::Mat overlay = vis.clone();
                    cv::fillConvexPoly(overlay, pts, cv::Scalar(40, 195, 40), cv::LINE_AA);
                    cv::addWeighted(overlay, 0.22, vis, 0.78, 0.0, vis);
                    cv::polylines(vis, pts, true, cv::Scalar(55, 255, 75), 4, cv::LINE_AA);

                    // Label near/far depth edges right on the trapezoid!
                    const int max_lbl_y = std::max(16, H - 24);
                    const int min_lbl_y = std::min(76, max_lbl_y);
                    const cv::Point lbl_pt(
                        std::clamp((pts[0].x + pts[1].x) / 2 - 220, 16, std::max(16, W - 360)),
                        std::clamp(std::min(pts[1].y, pts[2].y) - 18, min_lbl_y, max_lbl_y));
                    cv::putText(vis, "3D HIT ZONE (270-530mm)", lbl_pt,
                                cv::FONT_HERSHEY_SIMPLEX, 0.85, cv::Scalar(75, 255, 110), 2, cv::LINE_AA);

                    if (sheet_seg.size() == 2) {
                        const cv::Point sp0(static_cast<int>(std::lround(sheet_seg[0][0])),
                                            static_cast<int>(std::lround(sheet_seg[0][1])));
                        const cv::Point sp1(static_cast<int>(std::lround(sheet_seg[1][0])),
                                            static_cast<int>(std::lround(sheet_seg[1][1])));
                        cv::line(vis, sp0, sp1, cv::Scalar(0, 220, 255), 4, cv::LINE_AA);
                        const int min_st_y = std::min(80, max_lbl_y);
                        const cv::Point st_pt(
                            std::clamp(sp1.x + 14, 16, std::max(16, W - 310)),
                            std::clamp(sp1.y + 8, min_st_y, max_lbl_y));
                        cv::putText(vis, "LIGHT SHEET", st_pt,
                                    cv::FONT_HERSHEY_SIMPLEX, 0.85, cv::Scalar(0, 220, 255), 2, cv::LINE_AA);
                    }
                } else {
                    int x0 = 0;
                    int x1 = W - 1;
                    int sx = -1;
                    if (rg.sheet_x_boundary_px > 0.0) {
                        sx = std::clamp(static_cast<int>(std::lround(rg.sheet_x_boundary_px)), 0, W - 1);
                        if (rg.tee_side_is_left) {
                            x1 = sx;
                        } else {
                            x0 = sx;
                        }
                    }
                    if (x1 > x0) {
                        cv::Mat overlay = vis.clone();
                        cv::rectangle(overlay, cv::Point(x0, 0), cv::Point(x1, H - 1),
                                      cv::Scalar(40, 190, 40), cv::FILLED);
                        cv::addWeighted(overlay, 0.16, vis, 0.84, 0.0, vis);
                        cv::rectangle(vis, cv::Point(x0 + 2, 2), cv::Point(x1 - 2, H - 3),
                                      cv::Scalar(50, 235, 50), 4);
                    }
                    if (sx >= 0) {
                        cv::line(vis, cv::Point(sx, 0), cv::Point(sx, H - 1),
                                 cv::Scalar(0, 220, 255), 4, cv::LINE_AA);
                        const int tx = std::clamp(sx + 12, 10, std::max(10, W - 320));
                        const int ty = std::min(92, std::max(28, H - 16));
                        cv::putText(vis, "SHEET LIMIT x=" + std::to_string(sx), cv::Point(tx, ty),
                                    cv::FONT_HERSHEY_SIMPLEX, 0.9, cv::Scalar(0, 220, 255), 2, cv::LINE_AA);
                    }
                }

                bool any_ready = false;
                for (const auto& b : out) {
                    ReadyBall3DInfo b3d{};
                    const bool ok = rg.use_3d_physical_zone
                                        ? IsBallInReadyZone3D(b, role, rig, rg, &b3d)
                                        : IsBallInReadyZone(b, rg, work_frame->height);
                    if (ok) any_ready = true;
                    const cv::Scalar color = ok ? cv::Scalar(40, 255, 60) : cv::Scalar(0, 165, 255);
                    const cv::Point ctr(static_cast<int>(std::lround(b.cx_px)),
                                        static_cast<int>(std::lround(b.cy_px)));
                    const int rad = std::max(4, static_cast<int>(std::lround(b.radius_px)));
                    cv::circle(vis, ctr, rad, color, 5, cv::LINE_AA);
                    cv::circle(vis, ctr, 5, color, cv::FILLED);
                    std::string tag = b3d.reason.empty() ? (ok ? "READY" : "OUT") : b3d.reason;
                    if (b3d.valid_3d) {
                        tag += " d=" + std::to_string(static_cast<int>(std::lround(b3d.depth_m * 1000.0))) +
                               "mm beh=" + std::to_string(static_cast<int>(std::lround(b3d.behind_sheet_m * 1000.0))) + "mm";
                    } else {
                        tag += " cx=" + std::to_string(static_cast<int>(std::lround(b.cx_px))) +
                               " r=" + std::to_string(rad);
                    }
                    const int lx = std::clamp(ctr.x - rad, 10, std::max(10, W - 460));
                    const int max_ly = std::max(16, H - 16);
                    const int min_ly = std::min(68, max_ly);
                    const int ly = std::clamp(ctr.y - rad - 12, min_ly, max_ly);
                    cv::putText(vis, tag, cv::Point(lx, ly),
                                cv::FONT_HERSHEY_SIMPLEX, 0.80, color, 2, cv::LINE_AA);
                }

                const std::string banner =
                    std::string(role == CameraRole::kCam0 ? "CAM0" : "CAM1") +
                    " READY FEED (" + SessionModeName(scfg.mode) + ") | dets=" +
                    std::to_string(out.size()) + (any_ready ? " | READY" : " | WAITING");
                cv::rectangle(vis, cv::Point(0, 0), cv::Point(W - 1, 52), cv::Scalar(16, 16, 16), cv::FILLED);
                cv::putText(vis, banner, cv::Point(16, 36), cv::FONT_HERSHEY_SIMPLEX, 0.95,
                            any_ready ? cv::Scalar(60, 255, 80) : cv::Scalar(220, 230, 240), 2, cv::LINE_AA);

                cv::Mat small;
                cv::resize(vis, small, cv::Size(W / 2, H / 2), 0, 0, cv::INTER_AREA);
                std::vector<uint8_t> jpg;
                if (cv::imencode(".jpg", small, jpg, {cv::IMWRITE_JPEG_QUALITY, 80}) && !jpg.empty()) {
                    const std::string role_name = (role == CameraRole::kCam0) ? "cam0" : "cam1";
                    const std::string tmp_path = img_dir + "/.v4_ready_" + role_name + ".jpg.tmp";
                    const std::string dst_path = img_dir + "/v4_ready_" + role_name + ".jpg";
                    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
                    if (ofs.is_open()) {
                        ofs.write(reinterpret_cast<const char*>(jpg.data()), static_cast<std::streamsize>(jpg.size()));
                        ofs.close();
                        if (ofs.good()) {
                            (void)::rename(tmp_path.c_str(), dst_path.c_str());
                        }
                    }
                }
            }
        }
        return out;
    };
    hooks.detect_balls = [detect_yolo](CameraRole role, const RawFrame& frame) {
        return detect_yolo(role, frame, nullptr, nullptr, 0.0);
    };
    hooks.detect_balls_with_bg = [detect_yolo](CameraRole role, const RawFrame& work,
                                               const RawFrame& raw, const RawFrame& bg, double scale) {
        return detect_yolo(role, work, &raw, &bg, scale);
    };
    auto prepare_equal_spin_crops = [](
        const RawFrame& frame1,
        const RawFrame& frame2,
        const BallDetection2D& det1,
        const BallDetection2D& det2,
        std::vector<float>& buf1,
        std::vector<float>& buf2,
        cv::Mat& crop1,
        cv::Mat& crop2,
        float& r1,
        float& r2) -> bool {
        int side1 = 0;
        int side2 = 0;
        if (!ExtractSquareBallCropLinear(frame1, det1.cx_px, det1.cy_px, det1.radius_px, side1, r1, buf1) ||
            !ExtractSquareBallCropLinear(frame2, det2.cx_px, det2.cy_px, det2.radius_px, side2, r2, buf2)) {
            return false;
        }
        crop1 = cv::Mat(side1, side1, CV_32FC1, buf1.data());
        crop2 = cv::Mat(side2, side2, CV_32FC1, buf2.data());
        // Match SpinPredictor contract: square crops of equal size around ball center.
        if (side1 != side2) {
            const int target_side = std::max(side1, side2);
            if (side1 != target_side) {
                r1 *= static_cast<float>(target_side) / static_cast<float>(side1);
                cv::Mat resized;
                cv::resize(crop1, resized, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
                crop1 = std::move(resized);
            }
            if (side2 != target_side) {
                r2 *= static_cast<float>(target_side) / static_cast<float>(side2);
                cv::Mat resized;
                cv::resize(crop2, resized, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
                crop2 = std::move(resized);
            }
        }
        return true;
    };
    auto camera_spin_z_range = [&rig, &scfg](CameraRole role, const SpinShotHint& spin_hint) -> SpinZRangeDeg {
        const Mat3d R_wc = (role == CameraRole::kCam0)
            ? rig.R_world_from_cam0
            : MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        const double fwd = (std::isfinite(spin_hint.forward_z_deg) && spin_hint.forward_z_deg >= 0.0)
            ? spin_hint.forward_z_deg
            : kDefaultSpinForwardZDeg;
        if (!rig.world_registered || !IsValidProperRotationMatrix(R_wc)) {
            return SpinZRangeDeg{-fwd, fwd};
        }
        return ComputeCameraSpinZRangeDeg(
            MatMul(R_wc, SpinSurfaceToOpticalBasis()),
            scfg.pipeline_cfg.flight_dir_horiz_world,
            spin_hint.reverse_z_deg,
            fwd);
    };
    if (want_spincnn) {
    hooks.spin_predict_on_bundle = [&spin_predictor, &spin_predictor_cam1, &scfg, spin_num_threads, prepare_equal_spin_crops, camera_spin_z_range](
        const JoinedShotBundle& bundle,
        CameraRole role,
        const BallDetection2D& det1,
        const BallDetection2D& det2,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg,
        const SpinShotHint& spin_hint) -> SpinPredictionOutput {
        SpinPredictionOutput sp_out{};
        SpinPredictor* sp_inst =
            (scfg.pipeline_cfg.enable_parallel_cam_spin && spin_predictor_cam1 && role == CameraRole::kCam1)
                ? spin_predictor_cam1.get()
                : spin_predictor.get();
        if (!sp_inst || !sp_inst->IsInitialized()) return sp_out;

        const RawFrame* f1 = bundle.GetCamFrame(role, det1.frame_index);
        const RawFrame* f2 = bundle.GetCamFrame(role, det2.frame_index);
        if (!f1 || !f2) return sp_out;

        struct ScopedOmpGuard {
            int prev = 0;
            bool on = false;
            ScopedOmpGuard(bool en, int n) : on(en && n > 0) {
                #ifdef _OPENMP
                if (on) { prev = omp_get_max_threads(); omp_set_num_threads(n); }
                #else
                (void)n;
                #endif
            }
            ~ScopedOmpGuard() {
                #ifdef _OPENMP
                if (on && prev > 0) omp_set_num_threads(prev);
                #endif
            }
        } omp_guard(scfg.pipeline_cfg.enable_parallel_cam_spin, spin_num_threads);

        std::vector<float> buf1, buf2;
        cv::Mat crop1, crop2;
        float r1 = 0.0f, r2 = 0.0f;
        if (!prepare_equal_spin_crops(*f1, *f2, det1, det2, buf1, buf2, crop1, crop2, r1, r2)) {
            return sp_out;
        }

        const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
        cv::Matx33d R_mid = cv::Matx33d::eye();
        const SpinPredictor::Result res = sp_inst->PredictContinuous(
            crop1, r1, crop2, r2,
            cv::Vec3d(view_offset_1_deg[0], view_offset_1_deg[1], view_offset_1_deg[2]),
            cv::Vec3d(view_offset_2_deg[0], view_offset_2_deg[1], view_offset_2_deg[2]),
            &R_mid, z_range.z_min_deg, z_range.z_max_deg);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
            }
        }
        sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback &&
                    IsValidProperRotationMatrix(sp_out.R_mid);
        sp_out.match_score = res.match_score;
        if (res.z_used_fallback && std::isfinite(res.match_score) && res.match_score > -1.0f &&
            IsValidProperRotationMatrix(sp_out.R_mid)) {
            sp_out.extra_peaks.push_back(WidePeakCandidate{sp_out.R_mid, res.match_score, false});
        }
        return sp_out;
    };
    hooks.spin_uniqueness_on_bundle = [&spin_predictor, prepare_equal_spin_crops, camera_spin_z_range](
        const JoinedShotBundle& bundle,
        CameraRole role,
        const BallDetection2D& det1,
        const BallDetection2D& det2,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg,
        const Mat3d& candidate_R_mid,
        float candidate_score,
        const SpinShotHint& spin_hint) -> SpinUniquenessOutput {
        SpinUniquenessOutput u_out{};
        if (!spin_predictor || !spin_predictor->IsInitialized()) return u_out;
        const RawFrame* f1 = bundle.GetCamFrame(role, det1.frame_index);
        const RawFrame* f2 = bundle.GetCamFrame(role, det2.frame_index);
        if (!f1 || !f2) return u_out;
        std::vector<float> buf1, buf2;
        cv::Mat crop1, crop2;
        float r1 = 0.0f, r2 = 0.0f;
        if (!prepare_equal_spin_crops(*f1, *f2, det1, det2, buf1, buf2, crop1, crop2, r1, r2)) {
            return u_out;
        }
        cv::Matx33d cand_cv = cv::Matx33d::eye();
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                cand_cv(r, c) = candidate_R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)];
        const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
        float margin = 0.0f;
        int n_comp = 0;
        u_out.ok = spin_predictor->EvaluateContinuousWideUniqueness(
            crop1, r1, crop2, r2,
            cv::Vec3d(view_offset_1_deg[0], view_offset_1_deg[1], view_offset_1_deg[2]),
            cv::Vec3d(view_offset_2_deg[0], view_offset_2_deg[1], view_offset_2_deg[2]),
            cand_cv, candidate_score, &margin, &n_comp, z_range.z_min_deg, z_range.z_max_deg);
        u_out.peak_margin = margin;
        u_out.distinct_competitors_evaluated = n_comp;
        return u_out;
    };
    hooks.spin_batch_score_on_bundle = [&spin_predictor, prepare_equal_spin_crops](
        const JoinedShotBundle& bundle,
        CameraRole role,
        const BallDetection2D& det1,
        const BallDetection2D& det2,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg,
        const std::vector<Mat3d>& R_mid_candidates) -> std::vector<float> {
        std::vector<float> scores(R_mid_candidates.size(), -1.0f);
        if (!spin_predictor || !spin_predictor->IsInitialized() || R_mid_candidates.empty()) return scores;
        const RawFrame* f1 = bundle.GetCamFrame(role, det1.frame_index);
        const RawFrame* f2 = bundle.GetCamFrame(role, det2.frame_index);
        if (!f1 || !f2) return scores;
        std::vector<float> buf1, buf2;
        cv::Mat crop1, crop2;
        float r1 = 0.0f, r2 = 0.0f;
        if (!prepare_equal_spin_crops(*f1, *f2, det1, det2, buf1, buf2, crop1, crop2, r1, r2)) {
            return scores;
        }
        std::vector<cv::Matx33d> cv_cands;
        cv_cands.reserve(R_mid_candidates.size());
        for (const auto& rm : R_mid_candidates) {
            cv::Matx33d m = cv::Matx33d::eye();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    m(r, c) = rm[static_cast<size_t>(r)][static_cast<size_t>(c)];
            cv_cands.push_back(m);
        }
        return spin_predictor->ScoreRotationsAtMidpointBatch(
            crop1, r1, crop2, r2,
            cv::Vec3d(view_offset_1_deg[0], view_offset_1_deg[1], view_offset_1_deg[2]),
            cv::Vec3d(view_offset_2_deg[0], view_offset_2_deg[1], view_offset_2_deg[2]),
            cv_cands);
    };
    }  // if (want_spincnn)
    const char* bg_sub_env = std::getenv("PITRAC_V4_BG_SUB");
    if (bg_sub_env && (*bg_sub_env == '0' || *bg_sub_env == 'f' || *bg_sub_env == 'F')) {
        scfg.pipeline_cfg.enable_bg_subtraction = false;
    }
    if (scfg.pipeline_cfg.enable_classical_strobe_bg) {
        GS_LOG_MSG(info, "Board v4 st>=2 classical strobe_bg detector ENABLED (mode=" + detector_mode_str + ")");
        hooks.detect_balls_classical = [&rig, &s1_refine_ms_acc](
            const JoinedShotBundle& raw_bundle,
            const JoinedShotBundle& work_bundle,
            std::vector<BallDetection2D>& det0_out,
            std::vector<BallDetection2D>& det1_out) -> bool {
            std::vector<ClassicalDetRecord> rec0, rec1;
            ClassicalDetectTimings timings{};
            DetectBallsClassicalStrobeBg(
                raw_bundle, work_bundle, rig, ClassicalDetectorConfig{},
                det0_out, det1_out, rec0, rec1, timings);
            s1_refine_ms_acc += timings.refine_ms;
            return true;
        };
    }
    hooks.poll_play_mode = []() -> std::optional<EffectivePlayMode> {
#ifdef __unix__
        const std::string body = GsHttpClient::GetInternalJson("/api/internal/session-mode");
        if (body.empty()) return std::nullopt;
        const std::string key = "\"effective_mode\"";
        const size_t kpos = body.find(key);
        if (kpos == std::string::npos) return std::nullopt;
        size_t pos = kpos + key.size();
        while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;
        if (pos >= body.size() || body[pos] != ':') return std::nullopt;
        ++pos;
        while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;
        if (pos >= body.size() || body[pos] != '"') return std::nullopt;
        ++pos;
        const size_t end = body.find('"', pos);
        if (end == std::string::npos) return std::nullopt;
        const std::string val = body.substr(pos, end - pos);
        if (val == "putt") return EffectivePlayMode::kPutt;
        if (val == "full_swing") return EffectivePlayMode::kFullSwing;
#endif
        return std::nullopt;
    };
    const char* c4_env = std::getenv("PITRAC_V4_ENABLE_C4_FALLBACK");
    const bool enable_c4 = want_spincnn && !(c4_env && (*c4_env == '0' || *c4_env == 'f' || *c4_env == 'F'));
    if (enable_c4) {
        GS_LOG_MSG(info, "Board v4 C4 Pass-2 stereo-corroborated wide spin fallback ENABLED");
        hooks.spin_wide_fallback_on_bundle = [&spin_predictor, &spin_predictor_cam1, &scfg, spin_num_threads, prepare_equal_spin_crops, camera_spin_z_range](
            const JoinedShotBundle& bundle,
            CameraRole role,
            const BallDetection2D& det1,
            const BallDetection2D& det2,
            const Vec3d& view_offset_1_deg,
            const Vec3d& view_offset_2_deg,
            const Mat3d* seed_R_mid,
            const SpinShotHint& spin_hint) -> SpinPredictionOutput {
            SpinPredictionOutput sp_out{};
            SpinPredictor* sp_inst =
                (scfg.pipeline_cfg.enable_parallel_cam_spin && spin_predictor_cam1 && role == CameraRole::kCam1)
                    ? spin_predictor_cam1.get()
                    : spin_predictor.get();
            if (!sp_inst || !sp_inst->IsInitialized()) return sp_out;
            const RawFrame* f1 = bundle.GetCamFrame(role, det1.frame_index);
            const RawFrame* f2 = bundle.GetCamFrame(role, det2.frame_index);
            if (!f1 || !f2) return sp_out;
            struct ScopedOmpGuard {
                int prev = 0;
                bool on = false;
                ScopedOmpGuard(bool en, int n) : on(en && n > 0) {
                    #ifdef _OPENMP
                    if (on) { prev = omp_get_max_threads(); omp_set_num_threads(n); }
                    #else
                    (void)n;
                    #endif
                }
                ~ScopedOmpGuard() {
                    #ifdef _OPENMP
                    if (on && prev > 0) omp_set_num_threads(prev);
                    #endif
                }
            } omp_guard(scfg.pipeline_cfg.enable_parallel_cam_spin, spin_num_threads);
            std::vector<float> buf1, buf2;
            cv::Mat crop1, crop2;
            float r1 = 0.0f, r2 = 0.0f;
            if (!prepare_equal_spin_crops(*f1, *f2, det1, det2, buf1, buf2, crop1, crop2, r1, r2)) {
                return sp_out;
            }
            cv::Matx33d seed_cv = cv::Matx33d::eye();
            const cv::Matx33d* seed_ptr = nullptr;
            if (seed_R_mid != nullptr) {
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        seed_cv(r, c) = (*seed_R_mid)[static_cast<size_t>(r)][static_cast<size_t>(c)];
                seed_ptr = &seed_cv;
            }
            const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
            cv::Matx33d R_mid = cv::Matx33d::eye();
            float margin = 0.0f;
            const SpinPredictor::Result res = sp_inst->PredictContinuousWideFallback(
                crop1, r1, crop2, r2,
                cv::Vec3d(view_offset_1_deg[0], view_offset_1_deg[1], view_offset_1_deg[2]),
                cv::Vec3d(view_offset_2_deg[0], view_offset_2_deg[1], view_offset_2_deg[2]),
                &R_mid, &margin, seed_ptr, z_range.z_min_deg, z_range.z_max_deg);
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) {
                    sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
                }
            }
            sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback &&
                        IsValidProperRotationMatrix(sp_out.R_mid);
            sp_out.match_score = res.match_score;
            sp_out.peak_margin = margin;
            sp_out.distinct_competitors_evaluated = res.distinct_competitors_evaluated;
            sp_out.used_extra_seed = res.used_extra_seed;
            sp_out.winner_from_extra_seed = res.winner_from_extra_seed;
            sp_out.extra_peaks.reserve(res.extra_peaks_mid.size());
            for (const auto& pk : res.extra_peaks_mid) {
                Mat3d pm{};
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        pm[static_cast<size_t>(r)][static_cast<size_t>(c)] = pk.first(r, c);
                sp_out.extra_peaks.push_back(WidePeakCandidate{pm, pk.second, false});
            }
            return sp_out;
        };
    }
    hooks.save_images = [](const JoinedShotBundle& bundle, const std::vector<uint8_t>& detected_frames) {
        const auto plan = PlanShotHistoryImages(bundle, detected_frames);
        std::vector<std::string> planned;
        planned.reserve(plan.size());
        for (const auto& entry : plan) {
            planned.push_back(entry.filename);
        }
        return planned;
    };
    hooks.save_images_post_publish = [&img_dir](const JoinedShotBundle& bundle,
                                                const std::vector<uint8_t>& detected_frames) {
        const auto plan = PlanShotHistoryImages(bundle, detected_frames);
        if (plan.empty()) {
            return;
        }
        const std::vector<int> jpg_params = {cv::IMWRITE_JPEG_QUALITY, 85};
        const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();
        const size_t n_frames = bundle.FrameCount();

        std::vector<uint8_t> composite_frames;
        for (uint8_t fi : detected_frames) {
            if (static_cast<size_t>(fi) >= n_frames) continue;
            if (bg_idx.has_value() && fi == *bg_idx) continue;
            composite_frames.push_back(fi);
        }
        std::sort(composite_frames.begin(), composite_frames.end());
        composite_frames.erase(std::unique(composite_frames.begin(), composite_frames.end()), composite_frames.end());
        if (composite_frames.empty()) {
            for (size_t fi = 0; fi < n_frames; ++fi) {
                if (bg_idx.has_value() && fi == static_cast<size_t>(*bg_idx)) continue;
                composite_frames.push_back(static_cast<uint8_t>(fi));
            }
        }

        auto build_cv_composite = [&](CameraRole role) -> cv::Mat {
            cv::Mat composite;
            size_t count = 0u;
            for (uint8_t fi : composite_frames) {
                const RawFrame* f = bundle.GetCamFrame(role, static_cast<size_t>(fi));
                if (!f || !f->valid || f->data.empty() || f->width == 0u || f->height == 0u ||
                    f->bytes_per_line < f->width ||
                    f->data.size() < static_cast<size_t>(f->bytes_per_line) * static_cast<size_t>(f->height)) {
                    continue;
                }
                cv::Mat gray(static_cast<int>(f->height), static_cast<int>(f->width), CV_8UC1,
                             const_cast<uint8_t*>(f->data.data()), static_cast<size_t>(f->bytes_per_line));
                if (composite.empty()) {
                    composite = gray.clone();
                    ++count;
                } else if (gray.rows == composite.rows && gray.cols == composite.cols) {
                    cv::max(composite, gray, composite);
                    ++count;
                }
            }
            return (count >= 2u) ? composite : cv::Mat();
        };

        std::string hero_fname;
        for (const auto& entry : plan) {
            const std::string full = img_dir + "/" + entry.filename;
            bool wrote = false;
            if (entry.is_composite) {
                cv::Mat comp = build_cv_composite(entry.role);
                if (!comp.empty()) {
                    wrote = cv::imwrite(full, comp, jpg_params);
                }
            } else if (entry.frame_index.has_value()) {
                const RawFrame* f = bundle.GetCamFrame(entry.role, *entry.frame_index);
                if (f && f->valid && !f->data.empty() && f->width > 0u && f->height > 0u &&
                    f->bytes_per_line >= f->width &&
                    f->data.size() >= static_cast<size_t>(f->bytes_per_line) * static_cast<size_t>(f->height)) {
                    cv::Mat gray(static_cast<int>(f->height), static_cast<int>(f->width), CV_8UC1,
                                 const_cast<uint8_t*>(f->data.data()), static_cast<size_t>(f->bytes_per_line));
                    wrote = cv::imwrite(full, gray, jpg_params);
                }
            }
            if (wrote && hero_fname.empty() && !entry.is_bg && !entry.is_composite) {
                hero_fname = entry.filename;
            }
        }
        if (!hero_fname.empty()) {
            GsHttpClient::PostImageReady(hero_fname);
        }
    };
    hooks.publish_result = [](const V2ProcessedShot&, const std::string& json_payload) {
        const std::string reply = GsHttpClient::PostResult(json_payload);
        return !reply.empty();
    };
    hooks.on_power_event = [](const std::string& event, const std::string& detail) {
        auto esc = [](const std::string& s) {
            std::string out;
            out.reserve(s.size() + 8);
            for (char c : s) {
                if (c == '\\' || c == '"') out.push_back('\\');
                if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
            }
            return out;
        };
        const std::string payload =
            "{\"event\":\"" + esc(event) + "\",\"detail\":\"" + esc(detail) + "\"}";
        (void)GsHttpClient::PostInternalJson("/api/internal/power-heartbeat", payload);
    };
    if (dataset_archive_active && !dataset_dir.empty()) {
        auto file_sha256_or_empty = [](const std::string& p) -> std::string {
            std::ifstream ifs(p, std::ios::binary);
            if (!ifs.is_open()) return "";
            std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            return bytes.empty() ? "" : ComputeSha256Hex(bytes.data(), bytes.size());
        };
        std::ostringstream pcfg_os;
        pcfg_os << std::fixed << std::setprecision(4)
                << "{\"max_sampson_px\":" << scfg.pipeline_cfg.max_sampson_px
                << ",\"max_reproj_px\":" << scfg.pipeline_cfg.max_reproj_px
                << ",\"enable_physical_radius_gate\":" << (scfg.pipeline_cfg.enable_physical_radius_gate ? "true" : "false")
                << ",\"position_uncertainty_mm\":" << scfg.pipeline_cfg.pulse_cfg.position_uncertainty_mm
                << ",\"enable_c4\":" << (enable_c4 ? "true" : "false")
                << ",\"enable_bg_subtraction\":" << (scfg.pipeline_cfg.enable_bg_subtraction ? "true" : "false")
                << ",\"detector_mode\":\"" << detector_mode_str << "\""
                << ",\"spin_backend\":\"" << spin_backend_str << "\"}";

        DatasetArchiveMetadata archive_meta{};
        archive_meta.tag = dataset_tag;
        archive_meta.shot_analogue_gain = scfg.shot_analogue_gain;
        archive_meta.swap_cameras = scfg.swap_cameras;
        archive_meta.flight_dir_horiz_world = scfg.pipeline_cfg.flight_dir_horiz_world;
        archive_meta.beam_duty_pct = scfg.beam_duty_pct;
        archive_meta.enable_c4 = enable_c4;
        archive_meta.ready_gate = ReadyGateModeName(scfg.ready_gate.EffectiveMode());
        archive_meta.require_ready_ball = scfg.ready_gate.IsP6Required();
        archive_meta.rig_file = dataset_rig_ref.rel_path;
        archive_meta.rig_sha256 = dataset_rig_ref.sha256;
        archive_meta.session_id = scfg.session_id;
        archive_meta.input_source = (scfg.shot_analogue_gain >= 2u) ? "raw12" : "grey8";
        archive_meta.yolo_model_sha256 = file_sha256_or_empty("/etc/pitrac/models/yolo26-ball-detector/best.ncnn.bin");
        archive_meta.spin_model_sha256 = want_spincnn
            ? file_sha256_or_empty("/etc/pitrac/models/spin-predictor/best.ncnn.bin")
            : std::string();
        archive_meta.pipeline_config_json = pcfg_os.str();
        hooks.archive_shot = [dataset_dir, archive_meta](
            const JoinedShotBundle& bundle,
            const std::vector<BallDetection2D>& det0,
            const std::vector<BallDetection2D>& det1,
            const V2ProcessedShot& shot,
            const std::string&) {
            std::string shot_dir;
            std::string arch_err;
            std::string subdir_name;
            if (ArchiveJoinedShotBundle(dataset_dir, bundle, det0, det1, shot, archive_meta, shot_dir, arch_err)) {
                subdir_name = std::filesystem::path(shot_dir).filename().string();
                GS_LOG_MSG(info, "Board v4 archived lossless dataset shot: " + shot_dir);
            } else {
                GS_LOG_MSG(warning, "Board v4 dataset archive failed for " + bundle.event_key + ": " + arch_err);
            }
            std::string led_err;
            if (!AppendJoinAttemptLedger(dataset_dir, bundle, &shot, subdir_name, archive_meta, led_err)) {
                GS_LOG_MSG(warning, "Board v4 attempt ledger append failed: " + led_err);
            }
        };
        hooks.archive_non_clean_join = [dataset_dir, archive_meta](const JoinedShotBundle& bundle) {
            std::string led_err;
            if (!AppendJoinAttemptLedger(dataset_dir, bundle, nullptr, "", archive_meta, led_err)) {
                GS_LOG_MSG(warning, "Board v4 non-clean attempt ledger append failed: " + led_err);
            }
        };
    }

    if (scfg.mode == SessionMode::kLiveOnce && (!dataset_archive_active || !detector || scfg.shot_analogue_gain < 2)) {
        GS_LOG_MSG(error, "Single-shot session requires lossless RAW12 archival and a working ball detector");
        backend.Close();
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }
    BoardV4SessionController controller(backend, board, rig, scfg, std::move(hooks));
    if (!controller.Start(err)) {
        GS_LOG_MSG(error, "Board v4 session controller start failed: " + err);
        backend.Close();
        (void)board.ReleaseShotSessionLease(lease_id, err);
        run_exit_code = failure_exit;
        return;
    }

    int standby_tick = 0;
    while (GolfSimGlobals::golf_sim_running_) {
        if (scfg.mode == SessionMode::kLiveOnce &&
            (controller.State() == SessionState::kStandby || controller.State() == SessionState::kDegraded)) {
            GS_LOG_MSG(info, "Supervised single-shot session ended; no automatic rearm");
            if (controller.State() == SessionState::kDegraded) run_exit_code = failure_exit;
            break;
        }
        if (board.IsLeaseLost()) {
            GS_LOG_MSG(error, "Board v4 SHOT_SESSION lease lost on pitrac-boardd disconnect; releasing cameras and exiting for supervised restart");
            run_exit_code = failure_exit;
            break;
        }
        if (controller.State() == SessionState::kStandby || controller.State() == SessionState::kDegraded) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (++standby_tick >= 20) {
                standby_tick = 0;
                const SessionStepReport sr = controller.StepOnce();
                if (sr.lease_lost || board.IsLeaseLost()) {
                    GS_LOG_MSG(error, "Board v4 SHOT_SESSION lease lost during standby heartbeat; exiting for supervised restart");
                    run_exit_code = failure_exit;
                    break;
                }
            }
        } else {
            const SessionStepReport sr = controller.StepOnce();
            if (sr.lease_lost || board.IsLeaseLost()) {
                GS_LOG_MSG(error, "Board v4 SHOT_SESSION lease lost during active session; releasing camera.lock and exiting for supervised restart");
                run_exit_code = failure_exit;
                break;
            }
            // Do not sleep when still cleanly armed after an idle wait slice expiry!
            if (!sr.armed_this_step && !sr.shot_processed &&
                sr.join_outcome != JoinOutcome::kIdleWaitSliceExpired &&
                !controller.IsJoinerArmed()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        }
    }

    controller.Stop();
    backend.Close();
    if (!board.IsLeaseLost()) {
        if (!board.ReleaseShotSessionLease(lease_id, err)) {
            GS_LOG_MSG(warning, "Board v4 lease release warning: " + err);
            if (scfg.mode == SessionMode::kLiveOnce) run_exit_code = failure_exit;
        } else {
            GS_LOG_MSG(info, "Board v4 released SHOT_SESSION lease cleanly");
        }
    }
}
#endif

// In Linux, this function will start running the actual LM code.
// In Windows, this function will run whatever tests are currently
// commented in to run.
void run_main(int argc, char* argv[])
{
    GS_LOG_TRACE_MSG(trace, "run_main called");

    // Start of testing
    GS_LOG_TRACE_MSG(trace, "Running on " + GolfSimPlatform);  //  platform.platform());
    GS_LOG_TRACE_MSG(trace, "OpenCV Version " + std::string(CV_VERSION));

    bool kStartInPuttingMode = false;
    GolfSimConfiguration::SetConstant("gs_config.modes.kStartInPuttingMode", kStartInPuttingMode);


#ifdef __unix__
    // What the program will do depends on its mode


    if (GolfSimOptions::GetCommandLineOptions().shutdown_) {
        GS_LOG_MSG(info, "Shutdown requested. Exiting.");
        GolfSimGlobals::golf_sim_running_ = false;
        return;
    }



    // In this mode, we just take a single picture and save it.
    if (GolfSimOptions::GetCommandLineOptions().camera_still_mode_) {
        if (golf_sim::v4::IsBoardV4Active()) {
            RunBoardV4StillCapture();
            return;
        }

        GS_LOG_TRACE_MSG(trace, "Running in camera_still_mode.");

        // Initialize cameras and system components
        if (!PerformSystemStartupTasks()) {
            GS_LOG_MSG(error, "Failed to PerformSystemStartupTasks.");
            return;
        }

        GsCameraNumber camera_number = (GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1 ||
                                        GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1BallLocation) ? GsCameraNumber::kGsCamera1 : GsCameraNumber::kGsCamera2;

        if (camera_number == GsCameraNumber::kGsCamera1) {
            GS_LOG_TRACE_MSG(trace, "Running in cam_still_mode on camera1 system.  Will take one picture.");
        }
        else {
            GS_LOG_TRACE_MSG(trace, "Running in  cam2 still mode on camera1 system.  Will take one strobed picture in camera2 system.");
        }
        cv::Mat image;

        GolfSimCamera camera;
        const CameraHardware::CameraModel camera_model = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraType : GolfSimCamera::kSystemSlot2CameraType;
        CameraHardware::LensType camera_lens_type = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1LensType : GolfSimCamera::kSystemSlot2LensType;
        CameraHardware::CameraOrientation camera_orientation = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraOrientation : GolfSimCamera::kSystemSlot2CameraOrientation;

        camera.camera_hardware_.init_camera_parameters(camera_number, camera_model, camera_lens_type, camera_orientation);

        if (!GolfSimCamera::TakeStillPicture(camera, image)) {
            GS_LOG_MSG(error, "FAILED to PulseStrobe::SendCameraPrimingPulses");
        }

        std::string save_file_name = GolfSimOptions::GetCommandLineOptions().output_filename_;

        if (save_file_name.empty()) {
            GS_LOG_TRACE_MSG(trace, "No output output_filename specified.  Will save picture as: " + std::string(LoggingTools::kDefaultSaveFileName));
            save_file_name = LoggingTools::kDefaultSaveFileName;
        }

        // Save the image
        LoggingTools::LogImage("", image, std::vector < cv::Point >{}, true, save_file_name);

        PerformSystemShutdownTasks();

        return;
    }

    if (GolfSimOptions::GetCommandLineOptions().perform_pulse_test_) {
        if (golf_sim::v4::IsBoardV4Active()) {
            GS_LOG_MSG(error, "Legacy --pulse_test disabled on Board v4 (use pitrac-boardd supervised diagnostics).");
            run_exit_code = 2;
            return;
        }
        GS_LOG_TRACE_MSG(trace, "Running in pulse test mode.");
        if (!PulseStrobe::InitGPIOSystem()) {
            GS_LOG_MSG(error, "Failed to InitGPIOSystem.");
            return;
        }

        PulseStrobe::SendCameraPrimingPulses(true /* use_high_speed */);

        while (GolfSimGlobals::golf_sim_running_) {
            PulseStrobe::SendExternalTrigger();
            sleep(2);
        }
        return;
    }

    switch (GolfSimOptions::GetCommandLineOptions().system_mode_) {

        case SystemMode::kCamera1:
        case SystemMode::kCamera1TestStandalone:
        {
            if (golf_sim::v4::IsBoardV4Active()) {
                GS_LOG_MSG(info, "Running Board v4 (PiTrac V2) native V4L2/pitrac-boardd session loop.");
                RunBoardV4SessionLoop();
                break;
            }
            GS_LOG_MSG(info, "Running in single-process mode (Camera2 runs as internal thread).");
            state::InitializingCamera1System camera1_state;
            RunGolfSimFsm(camera1_state);
            break;
        }

        case SystemMode::kTestSpin:
        {
                GS_LOG_MSG(info, "Running in kTestSpin mode.");

                TestSpin();
                break;
        }

        case SystemMode::kTest:
        {
            if (golf_sim::v4::IsBoardV4Active()) {
                GS_LOG_MSG(error, "Legacy SystemMode::kTest disabled on Board v4 (uses legacy GPIO/libcamera).");
                run_exit_code = 2;
                return;
            }
            GS_LOG_MSG(info, "Running in mode:  SystemMode::kTest.");

            if (!PerformSystemStartupTasks()) {
                GS_LOG_MSG(error, "Failed to PerformSystemStartupTasks.");
                return;
            }

            if (kStartInPuttingMode) {
                GS_LOG_MSG(info, "Starting in Putting Mode.");
                GolfSimClubs::SetCurrentClubType(GolfSimClubs::GsClubType::kPutter);
            }
            else {
                GolfSimClubs::SetCurrentClubType(GolfSimClubs::GsClubType::kDriver);
            }

            testAnalyzeStrobedBalls();
            // test_hit_trigger();
            break;
        }

        case SystemMode::kCamera1AutoCalibrate:
        case SystemMode::kCamera2AutoCalibrate:
        {
            if (golf_sim::v4::IsBoardV4Active()) {
                GS_LOG_MSG(error, "Legacy auto-calibration disabled on Board v4 (use /board-v4 RAW12 ChArUco calibration).");
                run_exit_code = 2;
                return;
            }
            GS_LOG_MSG(info, "Running in kCamera1AutoCalibrate or kCamera2AutoCalibrate mode.");

            // Initialize cameras and system components
            if (!PerformSystemStartupTasks()) {
                GS_LOG_MSG(error, "Failed to PerformSystemStartupTasks.");
                run_exit_code = 1;
                return;
            }

            GsCameraNumber camera_number = (GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1AutoCalibrate ?
                                        GsCameraNumber::kGsCamera1 : GsCameraNumber::kGsCamera2);

            GolfSimCalibration calibrator;

            // We will want to send a calibration message to any monitor UIs
            if (!calibrator.AutoCalibrateCamera(camera_number)) {
                GS_LOG_MSG(error, "Failed to AutoCalibrateCamera.");
                run_exit_code = 1;
                return;
            }

            break;
        }

        case SystemMode::kCamera1Calibrate:
        case SystemMode::kCamera2Calibrate:
        {
            if (golf_sim::v4::IsBoardV4Active()) {
                GS_LOG_MSG(error, "Legacy focal-length calibration disabled on Board v4 (use /board-v4 RAW12 ChArUco calibration).");
                run_exit_code = 2;
                return;
            }
            GS_LOG_MSG(info, "Running in kCamera1Calibrate or kCamera2Calibrate mode.");

            // We will want to send a calibration message to any monitor UIs
            GsHttpClient::Init("localhost", GolfSimOptions::GetCommandLineOptions().web_server_port_);

            GolfBall ball;
            cv::Mat img;
            // In addition to checking for the ball, this method will send results
            // to the web server if we are in calibration mode.

            GS_LOG_MSG(info, "Calibration Results (distance from kCamera (1 OR 2) PositionsFromExpectedBallMeters):");
            double average_focal_length = 0.0;
            const int number_attempts = 20;
            int number_samples = 0;

            for (int i = 0; i < number_attempts; i++) {
                if (!CheckForBall(ball, img)) {
                    GS_LOG_TRACE_MSG(trace, "Failed to CheckForBall - skipping");
                    continue;
                }

                number_samples++;
                GS_LOG_TRACE_MSG(trace, "Performing focal length calibration");

                average_focal_length += ball.calibrated_focal_length_;
                std::string calibration_results_message = "Focal Length = " + std::to_string(ball.calibrated_focal_length_) + ".";
                GS_LOG_MSG(info, calibration_results_message);
#ifdef __unix__
                GsUISystem::SendIPCStatusMessage(GsIPCResultType::kCalibrationResults, calibration_results_message);
#endif
            }

            average_focal_length /= number_samples;
            GS_LOG_MSG(info, "====>  Average Focal Length = " + std::to_string(average_focal_length) + ".Set this value into the gs_config.json file.");
        }
        break;

        case SystemMode::kAutomatedTesting:
        {
            if (!GsAutomatedTesting::TestBallPosition()) {
                GS_LOG_MSG(info, "Failed to TestBallPosition.");
                return;
            }
        }
        break;

        case SystemMode::kCamera1BallLocation:
        case SystemMode::kCamera2BallLocation:
        {
            if (golf_sim::v4::IsBoardV4Active()) {
                GS_LOG_MSG(error, "Legacy ball-location mode disabled on Board v4 (use /board-v4 Cockpit preview & YOLO overlay).");
                run_exit_code = 2;
                return;
            }
            GS_LOG_MSG(info, "Running in kCamera1BallLocation or kCamera2BallLocation mode.");


            // Initialize cameras and system components
            if (!PerformSystemStartupTasks()) {
                GS_LOG_MSG(error, "Failed to PerformSystemStartupTasks.");
                return;
            }

            GsCameraNumber camera_number = (GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1 ||
                                            GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1BallLocation) ? GsCameraNumber::kGsCamera1 : GsCameraNumber::kGsCamera2;

            if (camera_number == GsCameraNumber::kGsCamera1) {
                GS_LOG_TRACE_MSG(trace, "Running in cam_still_mode on camera1 system.  Will take one picture.");
            }
            else {
                GS_LOG_TRACE_MSG(trace, "Running in  cam2 still mode on camera1 system.  Will take one strobed picture in camera2 system.");
            }


            GolfBall ball;
            cv::Mat img;
            std::vector<cv::Vec3d> camera_positions_from_origin = std::vector<cv::Vec3d>({ GolfSimCamera::kCamera1PositionsFromExpectedBallMeters, GolfSimCamera::kCamera2PositionsFromExpectedBallMeters });

            GolfSimCamera camera;
            const CameraHardware::CameraModel camera_model = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraType : GolfSimCamera::kSystemSlot2CameraType;
            CameraHardware::LensType camera_lens_type = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1LensType : GolfSimCamera::kSystemSlot2LensType;
            CameraHardware::CameraOrientation camera_orientation = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraOrientation : GolfSimCamera::kSystemSlot2CameraOrientation;

            camera.camera_hardware_.init_camera_parameters(camera_number, camera_model, camera_lens_type, camera_orientation);

            int i = 0;

            while (GolfSimGlobals::golf_sim_running_) {


                if (!GolfSimCamera::TakeStillPicture(camera, img)) {
                    GS_LOG_MSG(error, "FAILED to PulseStrobe::SendCameraPrimingPulses");
                }


                cv::Vec2i search_area_center = camera.GetExpectedBallCenter();

                bool expectBall = false;
                bool success = camera.GetCalibratedBall(camera, img, ball, search_area_center, expectBall);

                std::vector<GolfBall> balls({ ball });
                std::vector<GolfBall> empty_balls;

                if (success) {

                    GS_LOG_MSG(info, "Found Ball - (X, Y, Z) (in cm): " + std::to_string(ball.distances_ortho_camera_perspective_[0]) + ", " +
                        std::to_string(ball.distances_ortho_camera_perspective_[1]) + ", " +
                        std::to_string(ball.distances_ortho_camera_perspective_[2]) + ". Radius: " + std::to_string(ball.measured_radius_pixels_) + "\n\n");


                    GolfSimCamera::ShowAndLogBalls("kCameraXBallLocation_" + std::to_string(i), img, balls, true);
                    GolfSimCamera::ShowAndLogBalls("kCameraXLocationImage_" + std::to_string(i), img, empty_balls, true);

                    cv::Mat gray_image;
                    cv::cvtColor(img, gray_image, cv::COLOR_BGR2GRAY);

                    i++;
                }
                else {
                    GS_LOG_MSG(warning, "Unable to find ball.  Check to ensure it is near the kCamera1 of kCamera2PositionsFromExpectedBallMeters and is adequately lit.");
                }

                GolfSimCamera::ShowAndLogBalls("LastAttemptedBallImage_" + std::to_string(i), img, empty_balls, true);

            }

            PerformSystemShutdownTasks();
        }
        break;

        default:
            break;
    }

#else
    if (kStartInPuttingMode) {
        GS_LOG_MSG(info, "Starting in Putting Mode.");
        GolfSimClubs::SetCurrentClubType(GolfSimClubs::GsClubType::kPutter);
    }
    else {
        GolfSimClubs::SetCurrentClubType(GolfSimClubs::GsClubType::kDriver);
    }


    switch (GolfSimOptions::GetCommandLineOptions().system_mode_) {

        case SystemMode::kAutomatedTesting:
        {
            GS_LOG_MSG(info, "Running in (Windows) kAutomatedTesting mode.");

            if (!GsAutomatedTesting::TestFinalShotResultData()) {
                GS_LOG_MSG(error, "Failed TestBallPosition().");
                return;
            }
            break;
        }

        case SystemMode::kCamera1AutoCalibrate:
        case SystemMode::kCamera2AutoCalibrate:
        {
            GS_LOG_MSG(info, "Running in kCamera1AutoCalibrate or kCamera2AutoCalibrate mode.");

            GsCameraNumber camera_number = (GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1AutoCalibrate ?
                GsCameraNumber::kGsCamera1 : GsCameraNumber::kGsCamera2);

            // We will want to send a calibration message to any monitor UIs
            if (!GolfSimCalibration::AutoCalibrateCamera(camera_number)) {
                GS_LOG_MSG(error, "Failed to AutoCalibrateCamera.");
                run_exit_code = 1;
                return;
            }

            break;
        }

        case SystemMode::kCamera1BallLocation:
        case SystemMode::kCamera2BallLocation:
        {
            GS_LOG_MSG(info, "Running in kCamera1BallLocation or kCamera2BallLocation mode.");

            // TBD - In Windows, this function is mostly just for debugging purposes
            // Now see if the ball location math will come up with a ball in the same place as the
            // calibration rig should have held that ball.
            GsCameraNumber camera_number = (GolfSimOptions::GetCommandLineOptions().system_mode_ == SystemMode::kCamera1BallLocation ?
                GsCameraNumber::kGsCamera1 : GsCameraNumber::kGsCamera2);

            GolfSimCamera camera;
            CameraHardware::CameraModel camera_model = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraType : GolfSimCamera::kSystemSlot2CameraType;
            CameraHardware::LensType camera_lens_type = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1LensType : GolfSimCamera::kSystemSlot2LensType;
			CameraHardware::CameraOrientation camera_orientation = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraOrientation : GolfSimCamera::kSystemSlot2CameraOrientation;
            camera.camera_hardware_.init_camera_parameters(camera_number, camera_model, camera_lens_type, camera_orientation);

            cv::Mat color_image;

            if (!GolfSimCamera::TakeStillPicture(camera, color_image)) {
                GS_LOG_MSG(error, "FAILED to TakeStillPicture");
                return;
            }

            GolfBall ball;

            camera_number = GolfSimOptions::GetCommandLineOptions().GetCameraNumber();
            camera_model = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraType : GolfSimCamera::kSystemSlot2CameraType;
            camera_lens_type = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1LensType : GolfSimCamera::kSystemSlot2LensType;
            camera_orientation = (camera_number == GsCameraNumber::kGsCamera1) ? GolfSimCamera::kSystemSlot1CameraOrientation : GolfSimCamera::kSystemSlot2CameraOrientation;

            camera.camera_hardware_.init_camera_parameters(camera_number, camera_model, camera_lens_type, camera_orientation);
            camera.camera_hardware_.firstCannedImageFileName = std::string("/mnt/VerdantShare/dev/GolfSim/LM/Images/") + "FirstWaitingImage";
            camera.camera_hardware_.firstCannedImage = color_image;

            cv::Vec2i search_area_center = camera.GetExpectedBallCenter();

            bool expectBall = false;
            bool success = camera.GetCalibratedBall(camera, color_image, ball, search_area_center, expectBall);

            if (!success) {
                GS_LOG_TRACE_MSG(trace, "Failed to GetCalibratedBall.");
                return;
            }

            GS_LOG_TRACE_MSG(info, "(Simulated) kCamera1BallLocation Sanity Check Returned a ball = " + ball.Format());

            break;
        }

        default:
        {
            // Comment in whichever tests you want to run in Windows here
            testAnalyzeStrobedBalls();
            // test_strobed_balls_detection();
            // TestBallPosition();
            // testSpinDetection();
            break;
        }
    }

#endif

    return;

    /*

    //TBD - Temporary to get ball location for action trigger test
    // First call will ensure we have the OpenCV library loaded by doing a dummy test
    for (int i = 0; i < 10; i++) {
        test_hit_trigger();
    }


    test_calibrated_location("D:\\GolfSim\\C++Code\\GolfSim\\ImageProcessing\\move_test_ball_present_1024w_00.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-3-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-4-feet-HiRes_01.png");



    test_calibrated_location("D:\\GolfSim\\C++Code\\GolfSim\\ImageProcessing\\move_test_ball_present_00.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-3-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-4-feet-HiRes_01.png");
    test_calibrated_location("./Images/FakePiCamGolfBall-Perfect-Clr-Green-2-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-3-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-Green-4-feet-HiRes_01.png");

    test_calibrated_location("./Images/FakePiCamGolfBall-Perfect-Clr-White-2-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-White-3-feet-HiRes_01.png",
        "./Images/FakePiCamGolfBall-Perfect-Clr-White-4-feet-HiRes_01.png");

    test_certain_images();

    test_all_test_files();
    */
}



int main(int argc, char *argv[])
{
    try {
        setup_signal_handlers();
        
        if (!GolfSimOptions::GetCommandLineOptions().Parse(argc, argv))
        {
            GS_LOG_MSG(error, "Could not GetCommandLineOptions.  Exiting.");
            return 1;
        }

	// If we're just showing the help information, that's already been
	// done when we called parse.  So just exit.
	if (GolfSimOptions::GetCommandLineOptions().help_)
	{
		return 1;
	}

        LoggingTools::InitLogging();

        GS_LOG_MSG(info, "Golf Sim Launch Monitor Started");

        GolfSimOptions::GetCommandLineOptions().Print();

        GS_LOG_MSG(info, "Loading configuration from the web server over HTTP");

        // Initialize fetches config through the HTTP client, so point it at the web server first.
        GsHttpClient::Init("localhost", GolfSimOptions::GetCommandLineOptions().web_server_port_);

        if (!GolfSimConfiguration::Initialize()) {
            GS_LOG_MSG(error, "Could not initialize configuration module.  Exiting.");
            return 1;
        }

        LoggingTools::ApplyLogLevel();

        const GolfSimOptions& options = GolfSimOptions::GetCommandLineOptions();
        GS_LOG_MSG(info, "Options from config: golfer_orientation=" + options.golfer_orientation_string_ +
            ", logging_level=" + options.logging_level_string_ +
            ", artifact_save_level=" + options.artifact_save_level_string_ +
            ", show_images=" + std::to_string(options.show_images_) +
            ", wait_keys=" + std::to_string(options.wait_for_key_on_images_) +
            ", practice_ball=" + std::to_string(options.practice_ball_) +
            ", search_center=" + std::to_string(options.search_center_x_) + "," + std::to_string(options.search_center_y_) +
            ", slot1 type/lens/orientation=" + std::to_string(GolfSimCamera::kSystemSlot1CameraType) + "/" +
                std::to_string(GolfSimCamera::kSystemSlot1LensType) + "/" + std::to_string(GolfSimCamera::kSystemSlot1CameraOrientation) +
            ", slot2 type/lens/orientation=" + std::to_string(GolfSimCamera::kSystemSlot2CameraType) + "/" +
                std::to_string(GolfSimCamera::kSystemSlot2LensType) + "/" + std::to_string(GolfSimCamera::kSystemSlot2CameraOrientation));

        LoggingTools::logging_tool_wait_for_keypress_ = options.wait_for_key_on_images_;

        // We prefer the command-line setting even if there's one in the .json config file
        if (!GolfSimOptions::GetCommandLineOptions().base_image_logging_dir_.empty()) {
            kBaseTestDir = GolfSimOptions::GetCommandLineOptions().base_image_logging_dir_;
        }
        else {
            // Attempt to get the image logging directory from the .json config file
#ifdef __unix__
            GolfSimConfiguration::SetConstant("gs_config.logging.kLinuxBaseImageLoggingDir", kBaseTestDir);
#else
            GolfSimConfiguration::SetConstant("gs_config.logging.kPCBaseImageLoggingDir", kBaseTestDir);
#endif
        }
        // If the configuration file forgot to add a "/" at the end of the logging directory, we should add it here ourselves
        if (!kBaseTestDir.empty() && kBaseTestDir.back() != '/') {
            kBaseTestDir += '/';
        }
        LoggingTools::kBaseImageLoggingDir = kBaseTestDir;


        if (!GolfSimGlobals::golf_sim_running_) return 0;  // Stop requested during startup.

        // Load class configuration values after JSON config is loaded
        BallImageProc::LoadConfigurationValues();
        GolfSimCamera::LoadConfigurationValues();

        int kConnectionBoardVersionIntValue = 3;
        std::optional<int> configured_board_version;
        if (GolfSimConfiguration::PropertyExists("gs_config.strobing.kConnectionBoardVersion")) {
            GolfSimConfiguration::SetConstant("gs_config.strobing.kConnectionBoardVersion", kConnectionBoardVersionIntValue);
            configured_board_version = kConnectionBoardVersionIntValue;
        }

        // Rev 3.1 §2.1: Resolve /etc/pitrac/hardware-profile.conf and cross-check
        // against HTTP config BEFORE any GPIO, SPI, Pico, or camera hardware access.
        const auto hw_profile = golf_sim::v4::ResolveRuntimeHardwareProfile(configured_board_version);
        if (!hw_profile.ok) {
            GS_LOG_MSG(error, "Hardware profile check failed closed: " + hw_profile.error);
            return 2;
        }
        golf_sim::v4::SetActiveHardwareProfile(hw_profile);
        GolfSimConfiguration::ConnectionBoardType kConnectionBoardVersion =
            (GolfSimConfiguration::ConnectionBoardType)hw_profile.board_version;

        if (hw_profile.IsBoardV4()) {
            GS_LOG_MSG(info, "Board v4 (PiTrac V2 RP2354B) profile active — legacy lgpio/BCM25/BCM26/SPI1/Pico hardware paths disabled.");
        } else if (kConnectionBoardVersion == GolfSimConfiguration::ConnectionBoardType::kVersion3_0) {
            GS_LOG_MSG(trace, "PiTrac is using a Version 3 Control Board, checking calibration.");

            int connector_board_dac_setting = -1;
            if (GolfSimConfiguration::PropertyExists("gs_config.strobing.kDAC_setting")) {
                GolfSimConfiguration::SetConstant("gs_config.strobing.kDAC_setting", connector_board_dac_setting);
            }

            if (connector_board_dac_setting < 0) {
                GS_LOG_MSG(error, "PiTrac is using a Version 3 Control Board, but the board does not appear to have been calibrated.  Shutting down.");
                return 1;
            }
        }

        run_main(argc, argv);

        GS_LOG_MSG(info, "PiTrac Launch Monitor shutting down normally...");

        // Signal all background threads to stop
        GolfSimGlobals::golf_sim_running_ = false;

        if (!golf_sim::v4::IsBoardV4Active()) {
            try {
                golf_sim::PulseStrobe::DeinitGPIOSystem();
                GS_LOG_MSG(info, "GPIO system cleaned up successfully");
            } catch (const std::exception& e) {
                GS_LOG_MSG(error, "Error during GPIO cleanup: " + std::string(e.what()));
            }
        }
        
    }
    catch (std::exception const& e)
    {
        GS_LOG_MSG(error, "Exception occurred. ERROR: *** " + std::string(e.what()) + " ***");

        if (!golf_sim::v4::IsBoardV4Active()) {
            try {
                golf_sim::PulseStrobe::DeinitGPIOSystem();
            } catch (...) {
                GS_LOG_MSG(error, "Failed to cleanup GPIO on exception");
            }
        }

        return -1;
    }

    GS_LOG_TRACE_MSG(trace, "Finished run_main.");

    // GS_LOG_TRACE_MSG(trace, "Waiting for any keypress to end program.");
    // cv::waitKey(0);

    GS_LOG_TRACE_MSG(trace, "Tests Complete");
    return run_exit_code;
}
