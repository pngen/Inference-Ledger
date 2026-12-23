// test_main.cpp
// Entry point for the deterministic unit-test suite.
// Apache License 2.0. Copyright 2026 Summon Software Labs.
#include "framework.hpp"

// Usage: iledger_tests [--only <case>]
int main(int argc, char** argv) {
  return ::testfw::execute(argc == 3 && std::string(argv[1]) == "--only" ? argv[2] : "");
}
