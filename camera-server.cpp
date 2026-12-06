#include <opencv2/opencv.hpp>
#include <iostream>
#include <mutex>
#include "httplib.h"

int main() {
    cv::VideoCapture cap("/dev/video0", cv::CAP_V4L2);
    if (!cap.isOpened()) {
        std::cerr << "Failed to open camera\n";
        return 1;
    }

    // Optional preferred settings
    cap.set(cv::CAP_PROP_FRAME_WIDTH, 640);
    cap.set(cv::CAP_PROP_FRAME_HEIGHT, 480);

    std::mutex cap_mutex;  // VideoCapture is not thread-safe

    httplib::Server svr;

    auto serve_snapshot = [&](const httplib::Request&, httplib::Response& res) {
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(cap_mutex);
            if (!cap.read(frame) || frame.empty()) {
                res.status = 500;
                res.set_content("Failed to capture frame", "text/plain");
                return;
            }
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

    svr.Get("/", serve_snapshot);
    svr.Get("/snapshot.jpg", serve_snapshot);

    std::cout << "Camera server listening on http://0.0.0.0:8080\n";
    std::cout << "Open http://<server-ip>:8080/ in a browser\n";

    if (!svr.listen("0.0.0.0", 8080)) {
        std::cerr << "Failed to start server (port in use?)\n";
        return 1;
    }

    return 0;
}
