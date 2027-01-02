# cpu_topology

The one table between the kernel's CPU numbers and the hardware's ids

## Layout

    include/cpu_topology/   public headers, reached as <cpu_topology/...>
    src/                  sources
    test/                 host-side tests, built with googletest

## Building and testing

The library is `//kernel/lib/cpu_topology`; its headers alone are
`//kernel/lib/cpu_topology:headers`. Tests are executables under
`//kernel/lib/cpu_topology/test` and run on the host, not in the kernel.
