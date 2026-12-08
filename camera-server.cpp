//
//  Copyright (c) 2026 Cesar Mello. All rights reserved.
//  MIT License
//

#include <opencv2/opencv.hpp>
#include <iostream>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>
#include "httplib.h"

int main() {
    constexpr auto kCameraIdle = std::chrono::seconds(10);
    constexpr auto kFrameInterval = std::chrono::milliseconds(100);

    auto base64_encode = [](const unsigned char* data, size_t len) {
        static const char table[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((len + 2) / 3) * 4);
        for (size_t i = 0; i < len; i += 3) {
            unsigned int n = static_cast<unsigned int>(data[i]) << 16;
            if (i + 1 < len) n |= static_cast<unsigned int>(data[i + 1]) << 8;
            if (i + 2 < len) n |= static_cast<unsigned int>(data[i + 2]);
            out.push_back(table[(n >> 18) & 63]);
            out.push_back(table[(n >> 12) & 63]);
            out.push_back(i + 1 < len ? table[(n >> 6) & 63] : '=');
            out.push_back(i + 2 < len ? table[n & 63] : '=');
        }
        return out;
    };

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

    auto frame_timestamp = [] {
        using clock = std::chrono::system_clock;
        auto now = clock::now();
        auto seconds = clock::to_time_t(now);
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                          now.time_since_epoch()) %
                      1000;
        std::tm tm{};
        localtime_r(&seconds, &tm);
        std::ostringstream out;
        out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S")
            << '.' << std::setfill('0') << std::setw(3) << millis.count();
        return out.str();
    };

    auto log_line = [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        std::cout << line << std::endl;
    };

    std::string html_path = "fish.html";
    {
        char buf[4096];
        ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            std::string exe(buf);
            auto slash = exe.find_last_of('/');
            if (slash != std::string::npos) {
                html_path = exe.substr(0, slash) + "/fish.html";
            }
        }
    }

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

    auto capture_jpeg = [&](std::vector<unsigned char>& jpeg, std::string& captured_at,
                            std::string& error) -> bool {
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(cap_mutex);
            if (!camera_open) {
                cap.open("/dev/video0", cv::CAP_V4L2);
                if (!cap.isOpened()) {
                    cap.release();
                    error = "Failed to open camera";
                    return false;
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
                error = "Failed to capture frame";
                return false;
            }

            captured_at = frame_timestamp();
            ++use_generation;
            idle_deadline = std::chrono::steady_clock::now() + kCameraIdle;
            cap_cv.notify_all();
        }

        std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, 85};
        if (!cv::imencode(".jpg", frame, jpeg, params)) {
            error = "Failed to encode JPEG";
            return false;
        }
        return true;
    };

    httplib::Server svr;

    svr.Get("/fish", [&](const httplib::Request&, httplib::Response& res) {
        std::ifstream in(html_path);
        if (!in) {
            res.status = 500;
            res.set_content("Failed to read " + html_path, "text/plain");
            return;
        }
        std::ostringstream html;
        html << in.rdbuf();
        res.set_content(html.str(), "text/html; charset=utf-8");
        res.set_header("Cache-Control", "no-cache, no-store, must-revalidate");
    });

    // One long-lived response, ten frames per second. text/event-stream is
    // what Safari will read incrementally; multipart fetch bodies are not.
    svr.Get("/fish/stream", [&](const httplib::Request&, httplib::Response& res) {
        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");
        auto primed = std::make_shared<bool>(false);
        res.set_chunked_content_provider(
            "text/event-stream",
            [&, primed](size_t, httplib::DataSink& sink) {
                if (!sink.is_writable()) {
                    return false;
                }
                if (!*primed) {
                    *primed = true;
                    const char comment[] = "retry: 1000\n: stream\n\n";
                    if (!sink.write(comment, sizeof(comment) - 1)) {
                        return false;
                    }
                }

                auto started = std::chrono::steady_clock::now();
                std::vector<unsigned char> jpeg;
                std::string captured_at;
                std::string error;
                if (!capture_jpeg(jpeg, captured_at, error)) {
                    return false;
                }

                std::string event = "data: ";
                event += captured_at;
                event += "\ndata: ";
                event += base64_encode(jpeg.data(), jpeg.size());
                event += "\n\n";
                if (!sink.write(event.data(), event.size())) {
                    return false;
                }

                auto elapsed = std::chrono::steady_clock::now() - started;
                if (elapsed < kFrameInterval && sink.is_writable()) {
                    std::this_thread::sleep_for(kFrameInterval - elapsed);
                }
                return sink.is_writable();
            });
    });

    svr.Get("/snapshot.jpg", [&](const httplib::Request&, httplib::Response& res) {
        std::vector<unsigned char> jpeg;
        std::string captured_at;
        std::string error;
        if (!capture_jpeg(jpeg, captured_at, error)) {
            res.status = 500;
            res.set_content(error, "text/plain");
            return;
        }
        res.set_content(reinterpret_cast<const char*>(jpeg.data()), jpeg.size(),
                        "image/jpeg");
        res.set_header("Cache-Control", "no-cache, no-store, must-revalidate");
    });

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
