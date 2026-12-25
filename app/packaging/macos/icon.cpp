// etvr_macos_icon LOGO.png FOLDER.iconset: the app's icon in every size, for iconutil
#include <cmath>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <string>

#include "ui/icons.hpp"

int main(int argc, char** argv) {
    if (argc != 3) return 1;
    for (const int points : {16, 32, 128, 256, 512}) {
        for (const int scale : {1, 2}) {
            const int size = points * scale;
            const int margin = static_cast<int>(std::lround(size * 100.0 / 1024));  // Apple's icon grid
            cv::Mat icon = etvr::icons::logo_tile(argv[1], size - 2 * margin, 0.08, 0.225);
            cv::copyMakeBorder(icon, icon, margin, margin, margin, margin, cv::BORDER_CONSTANT, cv::Scalar::all(0));
            cv::cvtColor(icon, icon, cv::COLOR_RGBA2BGRA);
            const std::string name = "icon_" + std::to_string(points) + "x" + std::to_string(points) + (scale == 2 ? "@2x" : "") + ".png";
            if (!cv::imwrite(std::string(argv[2]) + "/" + name, icon)) return 1;
        }
    }
    return 0;
}
