#include "redundancy_io_authority_file.h"
#include <filesystem>
#include <cassert>
#include <iostream>

int main() {
    char pattern[] = "/tmp/opcbridge-execution-detection-XXXXXX";
    assert(mkdtemp(pattern));
    const std::filesystem::path directory(pattern), marker = directory / "role.env";
    RedundancyIoAuthorityFile standalone(nullptr, true, marker.string());
    assert(!standalone.enabled());
    std::ofstream(marker) << "configured";
    assert(standalone.enabled());
    assert(!standalone.admit()); // No confirmed role, even though config exists.
    std::filesystem::remove(marker);
    assert(standalone.enabled()); // Configuration disappearance cannot release the guard.
    assert(!standalone.admit());
    const auto missing = (directory / "missing-grant").string();
    RedundancyIoAuthorityFile explicitPath(missing.c_str());
    assert(explicitPath.enabled() && !explicitPath.admit());
    RedundancyIoAuthorityFile legacy(nullptr);
    assert(!legacy.enabled());
    std::filesystem::remove_all(directory);
    std::cout << "Execution role detection and fail-closed configuration checks passed\n";
}
