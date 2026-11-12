# S32K34x Port Notes

This directory contains the shared S32K34x Cortex-M7 port for `flyos-standard`.

Use this port for S32K342/S32K344-class projects. The RTOS port handles the common Cortex-M7 exception and context-switching layer; each board project still provides its own SDK target, generated headers, linker script, startup code, and debugger device configuration.

The default port supplies privileged task contexts and a plain static Idle stack. With `FLYOS_PORT_CONTEXT_HOOKS=1`, the application must supply `flyos_port_get_idle_stack()`, `flyos_port_context_validate/save/select()`, and `flyos_port_svc_prepare/dispatch()`. See `../flyos_port.h` for their declarations and context contract. The Idle buffer must have static lifetime, meet the port alignment requirement, and provide at least `FLYOS_IDLE_STACK_SIZE` usable bytes.

Custom stack guards, MPU layout, execution-domain permissions, and fixed-task creation policies belong to the application integration. The generic kernel does not calculate guard prefixes, restrict task creation to startup, or include project headers. The `validate/prepare` call chains must use only integer registers and validate context ranges before saving or restoring them.
