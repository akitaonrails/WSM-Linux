#include "wsm/provision_recovery_checks.hpp"

#include <iostream>

using wsm::runtime::detail::should_retry_staged_install;

static_assert(should_retry_staged_install(true, false, false));
static_assert(!should_retry_staged_install(false, false, false));
static_assert(!should_retry_staged_install(true, true, false));
static_assert(!should_retry_staged_install(true, false, true));
static_assert(!should_retry_staged_install(true, true, true));

int main() {
    // The shell regression executes the same APFS check as the production daemon.
    std::cout << wsm::runtime::detail::staged_install_probe << '\n';
}
