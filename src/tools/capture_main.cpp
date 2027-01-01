// xermu_capture's entry: the capture code of xermu --headless (capture.cpp)
// as a tool of its own.
#include "temp_hdd.hpp"
#include "xermu_version.h"

int capture_main(int argc, char** argv, const char* version);   // capture.cpp

int main(int argc, char** argv) {
    // A fresh hard disk for this run unless XERMU_HDD_DIR is set (temp_hdd.hpp).
    static xermu_tools::TempHddDir temp_hdd;
    return capture_main(argc, argv, XERMU_VERSION);
}
