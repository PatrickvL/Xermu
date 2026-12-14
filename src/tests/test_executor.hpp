// The tests' Executor: with the machine options the Xbox sets
// (Executor::set_machine_options, as XboxSystem does).  Executor's own
// defaults are those of a generic CPU; a generic-CPU test turns them off.
#pragma once
#include "../cpu/executor.hpp"
#include <memory>

inline std::unique_ptr<Executor> make_test_executor() {
    auto e = std::make_unique<Executor>();
    e->set_machine_options(true);
    return e;
}
