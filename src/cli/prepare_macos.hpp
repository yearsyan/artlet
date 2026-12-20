#pragma once

namespace artlet::cli {

// Check installed host libraries without starting a VM or executing guest code.
int prepare_macos(int argc, char** argv);

}  // namespace artlet::cli
