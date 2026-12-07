[![Build Status](https://github.com/pqrs-org/cpp-osx-file_monitor/workflows/CI/badge.svg)](https://github.com/pqrs-org/cpp-osx-file_monitor/actions)
[![License](https://img.shields.io/badge/license-Boost%20Software%20License-blue.svg)](https://github.com/pqrs-org/cpp-osx-file_monitor/blob/main/LICENSE.md)

# cpp-osx-file_monitor

A wrapper class of File System Events API.

## Requirements

cpp-osx-file_monitor depends the following classes.

- [pqrs::cf::array](https://github.com/pqrs-org/cpp-cf-array)
- [pqrs::cf::string](https://github.com/pqrs-org/cpp-cf-string)
- [pqrs::dispatcher](https://github.com/pqrs-org/cpp-dispatcher)
- [pqrs::filesystem](https://github.com/pqrs-org/cpp-filesystem)
- [pqrs::gsl](https://github.com/pqrs-org/cpp-gsl)
- [pqrs::signal_slot](https://github.com/pqrs-org/cpp-signal_slot)

## Install

Copy `include/pqrs` and `vendor/vendor/include` directories into your include directory.

## Refreshing vendored dependencies

Run the following command from the repository root.

```shell
make -C vendor update
```
