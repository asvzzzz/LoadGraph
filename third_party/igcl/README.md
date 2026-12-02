# third_party/igcl

`igcl_api.h` - the official header of the Intel(R) Graphics Control Library
(IGCL), copied verbatim from Intel's public repository:

- repository: https://github.com/intel/drivers.gpu.control-library
- file:       include/igcl_api.h (branch master, fetched 2026-12-03)
- license:    Intel Software License Agreement 10.07.21 - see `LICENSE.Intel.txt`
              (reproduced here because that agreement requires the copyright
              notice and the terms of use to accompany any redistribution of
              the header). The agreement permits redistributing the IGCL
              header files for use on Intel platforms, which is exactly what
              this copy is used for.

## Why the header is here

`src/lib_sensors/intel_monitor.cpp` talks to IGCL through `ControlLib.dll`,
which Intel installs together with the graphics driver. The types of the
structures passed to the driver (each of them carries `Size` and `Version`
fields and reserved padding) must match the driver's expectations byte for
byte, so the declarations are taken from Intel rather than rewritten by hand.

Nothing Intel-specific is linked into the executable: the header is used for
type definitions only, every entry point is resolved at runtime with
`LoadLibraryExW` + `GetProcAddress`, and the include path is added for the
sensors target on Windows only. A build on Linux never sees this directory.

Before including the header, `intel_monitor.h` defines `CTL_APIEXPORT` to an
empty macro: the header otherwise declares its functions with
`__declspec(dllexport)`, which would make the linker try to export symbols
this module does not define.
