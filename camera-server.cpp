#include <opencv2/opencv.hpp>
#include <iostream>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <sstream>
#include "httplib.h"

int main() {
    constexpr auto kCameraIdle = std::chrono::seconds(10);

    std::mutex cap_mutex;  // VideoCapture is not thread-safe
    std::mutex log_mutex;
    std::condition_variable cap_cv;
    cv::VideoCapture cap;
    bool camera_open = false;
    bool stopping = false;
    std::uint64_t use_generation = 0;
    std::chrono::steady_clock::time_point idle_deadline{};

    auto timestamp = [] {
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        std::ostringstream out;
        out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
        return out.str();
    };

    auto log_line = [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        std::cout << line << std::endl;
    };

    // Close the camera after 10 seconds without a capture.
    std::thread idle_thread([&] {
        std::unique_lock<std::mutex> lock(cap_mutex);
        while (!stopping) {
            if (!camera_open) {
                cap_cv.wait(lock, [&] { return stopping || camera_open; });
                continue;
            }

            const auto generation = use_generation;
            const auto deadline = idle_deadline;
            if (cap_cv.wait_until(lock, deadline, [&] {
                    return stopping || !camera_open || use_generation != generation;
                })) {
                continue;
            }

            if (camera_open && use_generation == generation) {
                cap.release();
                camera_open = false;
                log_line(timestamp() + " camera closed");
            }
        }

        if (camera_open) {
            cap.release();
            camera_open = false;
        }
    });

    struct StopIdle {
        std::thread& thread;
        std::mutex& mu;
        std::condition_variable& cv;
        bool& stopping;

        StopIdle(std::thread& thread_in, std::mutex& mu_in,
                 std::condition_variable& cv_in, bool& stopping_in)
            : thread(thread_in), mu(mu_in), cv(cv_in), stopping(stopping_in) {}

        ~StopIdle() {
            {
                std::lock_guard<std::mutex> lock(mu);
                stopping = true;
            }
            cv.notify_all();
            if (thread.joinable()) {
                thread.join();
            }
        }
    } stop_idle(idle_thread, cap_mutex, cap_cv, stopping);

    httplib::Server svr;

    auto serve_snapshot = [&](const httplib::Request&, httplib::Response& res) {
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(cap_mutex);
            if (!camera_open) {
                cap.open("/dev/video0", cv::CAP_V4L2);
                if (!cap.isOpened()) {
                    cap.release();
                    res.status = 500;
                    res.set_content("Failed to open camera", "text/plain");
                    return;
                }
                cap.set(cv::CAP_PROP_FRAME_WIDTH, 640);
                cap.set(cv::CAP_PROP_FRAME_HEIGHT, 480);
                camera_open = true;
                log_line(timestamp() + " camera opened");
            }

            if (!cap.read(frame) || frame.empty()) {
                cap.release();
                camera_open = false;
                cap_cv.notify_all();
                res.status = 500;
                res.set_content("Failed to capture frame", "text/plain");
                return;
            }

            ++use_generation;
            idle_deadline = std::chrono::steady_clock::now() + kCameraIdle;
            cap_cv.notify_all();
        }

        std::vector<uchar> jpeg;
        std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, 85};
        if (!cv::imencode(".jpg", frame, jpeg, params)) {
            res.status = 500;
            res.set_content("Failed to encode JPEG", "text/plain");
            return;
        }

        res.set_content(reinterpret_cast<const char*>(jpeg.data()),
                        jpeg.size(),
                        "image/jpeg");
        res.set_header("Cache-Control", "no-cache, no-store, must-revalidate");
    };

    svr.Get("/fish", serve_snapshot);
    svr.Get("/snapshot.jpg", serve_snapshot);

    svr.set_logger([&](const httplib::Request& req, const httplib::Response& res) {
        log_line(timestamp() + " " + req.remote_addr + " " + req.method + " " +
                 req.path + " " + std::to_string(res.status));
    });

    log_line(timestamp() + " Camera server listening on http://0.0.0.0:8080");
    log_line(timestamp() + " Open http://<server-ip>:8080/fish in a browser");

    if (!svr.listen("0.0.0.0", 8080)) {
        std::cerr << "Failed to start server (port in use?)\n";
        return 1;
    }

    return 0;
}
