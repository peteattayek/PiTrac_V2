# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Host-only exercise of camd's guided handler with fake camera, socket and file I/O."""

import json
import pathlib
import shutil
import subprocess
import tempfile
import unittest


IMAGE = pathlib.Path(__file__).resolve().parents[1]


class TestGuidedCamd(unittest.TestCase):
    def test_stream(self):
        source = (IMAGE / "v4_camd_main.cpp").read_text(encoding="utf-8")

        def section(start, end):
            begin = source.index(start)
            return source[begin:source.index(end, begin)]

        # Compile the production control flow, RAW12 math, and path checks.
        # Do not include the service entry point or link a camera backend.
        code = "\n".join([
            STANDINS,
            section("std::string JsonEscape(", "bool PeerAllowed("),
            section("bool SplitSafeRelativeComponents(", "bool OpenDirNoFollowUnderRoot("),
            section("bool IsPathAllowedUnder(", "bool ProbeCameraLockBusy("),
            section("bool IsGreyFrameBufferValid(", "bool WriteAtomicBytes("),
            section("bool SendAllLine(", "std::string SanitizeTagToken("),
            section("bool BuildGrey8PgmBytes(", "\n}\n") + "\n}",
            section("    std::string HandleGuidedCalStream(", "\nprivate:"),
            MAIN,
        ])
        with tempfile.TemporaryDirectory() as td:
            cpp = pathlib.Path(td) / "host.cpp"
            exe = pathlib.Path(td) / "host.exe"
            cpp.write_text(code, encoding="utf-8")
            if shutil.which("cl"):
                cmd = ["cl", "/nologo", "/std:c++20", "/EHsc", "/W4", "/WX", "/utf-8",
                       f"/I{IMAGE}", str(cpp), f"/Fe{exe}"]
            elif shutil.which("g++"):
                cmd = ["g++", "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror",
                       f"-I{IMAGE}", str(cpp), "-o", str(exe)]
            else:
                self.skipTest("needs C++20 (use vcvars64.bat on Windows)")
            subprocess.run(cmd, cwd=td, check=True, timeout=90)
            commands = [
                {"cmd": "prepare_strobe"},
                {"cmd": "grab", "id": 1, "after_strobe": True},
                {"cmd": "commit_last", "cam0_raw12": "/var/lib/pitrac/shots/../bad.raw12"},
                {"cmd": "commit_last", "cam0_raw12": "/var/lib/pitrac/shots/test.raw12",
                 "cam0_grey8": "/var/lib/pitrac/shots/test.pgm"},
                {"cmd": "grab", "id": 2, "after_strobe": True},
                {"cmd": "grab", "id": 3, "after_strobe": False},
                {"cmd": "grab", "id": 4, "after_strobe": False},
                {"cmd": "grab", "id": 5, "after_strobe": False},
                {"cmd": "commit_last", "cam0_raw12": "/var/lib/pitrac/shots/stale.raw12"},
                {"cmd": "stop"},
            ]
            run = subprocess.run([str(exe)], cwd=td, input="".join(json.dumps(c) + "\n" for c in commands),
                                 text=True, capture_output=True, check=True, timeout=15)
            ready, drain, lit, bad, saved, skew, ambient, resynced, late, stale, stop, idle, counts = map(
                json.loads, run.stdout.splitlines())
            self.assertEqual(ready["base_mean0"], 100)
            self.assertEqual(ready["max_duration_s"], 45)
            self.assertTrue(drain["ready"])
            self.assertTrue(lit["strobe_detected"])
            for role in ("cam0", "cam1"):
                self.assertEqual(lit[role]["sequence"], 19)  # warmup, 16 stale, hot pixel, illuminated
                self.assertEqual(lit[role]["mean12"], 500)
                self.assertEqual(lit[role]["dmean12"], 400)
                self.assertEqual(lit[role]["sat_frac"], 0)
                self.assertEqual(ambient[role]["sequence"], 37)
            # grab 4 straddled CAM0/CAM1 EOFs (CAM0 100 ms earlier); 1-frame catch-up advances CAM0 only.
            self.assertTrue(resynced["ok"])
            self.assertEqual(resynced["cam0"]["sequence"], 39)
            self.assertEqual(resynced["cam1"]["sequence"], 38)
            self.assertEqual(bad["error"], "INVALID_PATH")
            self.assertEqual(saved["cam0_raw12_bytes"], 3360000)
            self.assertFalse(skew["strobe_detected"])
            self.assertEqual(late["error"], "NO_EXPOSURE_OVERLAP")
            self.assertEqual(stale["error"], "NO_FRAME")
            self.assertEqual(stop["reason"], "client_stop")
            self.assertEqual(idle["event"], "stream_ready")
            self.assertEqual(idle["max_duration_s"], 60)
            self.assertEqual(counts, [2, 2, 8, 2])  # opens, closes, previews, accepted writes
            self.assertIn("client_idle_timeout", run.stderr)


STANDINS = r'''
#include "camera_backend.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#ifndef _MSC_VER
#include <sys/time.h>
#include <sys/types.h>
#endif
using namespace golf_sim::v4;
std::mutex op_mutex_;
std::string lock_path_, input;
std::atomic<bool> g_running{true};
int opens=0, closes=0, previews=0, writes=0;
struct ScopedFd {};
int LookupGroupGid(const char*) { return 1; }
bool OpenDirNoFollowUnderRoot(const std::string&, const std::vector<std::string>&,
                              bool, int, int, ScopedFd&) { return true; }
constexpr int SOL_SOCKET=0, SO_SNDTIMEO=0, MSG_NOSIGNAL=0, CV_8UC1=0;
constexpr short POLLIN=1, POLLERR=2, POLLNVAL=4, POLLHUP=8;
struct pollfd { int fd; short events, revents; };
#ifdef _MSC_VER
using gid_t=int;
using ssize_t=long long;
struct timeval { long sec, usec; };
#endif
int setsockopt(int,int,int,const void*,size_t) { return 0; }
int poll(pollfd* p,int,int ms) {
    if (!input.empty()) { p->revents=POLLIN; return 1; }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms)); return 0;
}
ssize_t recv(int,char* dst,size_t len,int) {
    const auto n=std::min(len,input.size());
    std::memcpy(dst,input.data(),n); input.erase(0,n); return static_cast<ssize_t>(n);
}
ssize_t send(int,const char* data,size_t len,int) {
    std::cout << std::string(data,len); return static_cast<ssize_t>(len);
}
namespace cv {
struct Size { int w,h; };
constexpr int INTER_AREA=1;
struct Mat {
    int rows=0, cols=0;
    Mat()=default;
    Mat(int h,int w,int,uint8_t*,size_t):rows(h),cols(w){}
};
void resize(const Mat&, Mat& dst, Size s,int,int,int) { dst.rows=s.h; dst.cols=s.w; }
}
bool WriteAtomicJpeg(const std::string&,const std::vector<std::string>&,const cv::Mat& m,int) {
    ++previews; return m.cols==800 && m.rows==700;
}
bool WriteAtomicBytes(const std::string& name,const std::vector<std::string>&,const uint8_t* p,size_t n,int) {
    ++writes;
    if (name.ends_with(".pgm")) return n>2240000 && p[0]=='P' && p[1]=='5';
    return n==3360000 && p[0]==31 && p[n-1]==0x44;
}
struct V4L2Mira220Backend {
    int seq[2]{};
    V4L2Mira220Backend(void*,void*,void*,const std::string&) {}
    static bool DiscoverDualMira220Witnesses(PhysicalCameraWitness&,PhysicalCameraWitness&,std::string&,bool) { return true; }
    bool OpenAndCommission(PhysicalCameraWitness&,PhysicalCameraWitness&,std::string&) { ++opens; return true; }
    bool EnterFreeRunningMode(CapturePixelFormat fmt,uint32_t,int,std::string&) {
        return fmt==CapturePixelFormat::kRaw12P;
    }
    void Close() { ++closes; }
    static bool UnpackRaw12PToScaledGrey8(const uint8_t*,uint32_t w,uint32_t h,uint32_t,
                                          uint32_t,std::vector<uint8_t>& out,int*) {
        out.resize(w*h); return true;
    }
    bool PollAndDequeue(CameraRole role,int timeout,RawFrame& f) {
        const int side = role==CameraRole::kCam0 ? 0 : 1;
        int& i=seq[side];
        if (timeout==0 && (i==17 || i==36 || i==37 || (side==0 && i==39) || (side==1 && i==38))) return false;
        f.sequence=static_cast<uint32_t>(++i);
        // i==20: strobe skew 125ms -> rejected.
        // grab 4: CAM0 i==38 is 100ms earlier than CAM1 i==38; catch-up CAM0 i==39 aligns to CAM1 i==38 (10ms).
        // grab 5: CAM0 i==40/41 stay 125ms away from CAM1 i==39 -> persistent skew rejected.
        int64_t ts = 1000000000;
        if (i==20) ts += side*125000000;
        else if (side==0 && i==38) ts = 1000000000;
        else if (side==1 && i==38) ts = 1100000000;
        else if (side==0 && i==39) ts = 1110000000;
        else if (side==1 && i==39) ts = 1500000000;
        else if (side==0 && (i==40 || i==41)) ts = 1300000000;
        f.timestamp_monotonic_ns=ts;
        f.valid=true; f.width=1600; f.height=1400; f.bytes_per_line=2416;
        f.bytes_used=f.height*f.bytes_per_line;
        f.data.resize(f.bytes_used,255);
        const uint8_t high=(i==19 || i==20) ? 31 : 6;
        for (size_t y=0;y<1400;++y) for (size_t x=0;x<2400;x+=3) {
            auto* p=f.data.data()+y*2416+x;
            p[0]=p[1]=high; p[2]=0x44;
        }
        if (i==18) f.data[0]=250; // isolated hot pixel, no mean rise
        return true;
    }
};
'''

MAIN = r'''
int main() {
    std::string line;
    while (std::getline(std::cin,line)) input+=line+"\n";
    std::cout << HandleGuidedCalStream(1,R"({"strobe_mode":true,"max_duration_s":99})") << "\n";
    std::cerr << HandleGuidedCalStream(1,R"({"max_duration_s":99})");
    std::cout << "[" << opens << "," << closes << "," << previews << "," << writes << "]\n";
}
'''
