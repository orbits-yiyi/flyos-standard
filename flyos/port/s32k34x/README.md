# S32K34x Port Notes

This directory contains the shared S32K34x Cortex-M7 port for `flyos-standard`.

Use this port for S32K342/S32K344-class projects. The RTOS port handles the common Cortex-M7 exception and context-switching layer; each board project still provides its own SDK target, generated headers, linker script, startup code, and debugger device configuration.
