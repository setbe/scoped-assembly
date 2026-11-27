# Scoped Assembly (SA)

Scoped Assembly is a source-to-source transpiler for AArch64. It takes `.sa`
files and emits GNU Assembler source (`.s`). It is designed for code in which
the exact instructions and their order matter, such as early boot and hardware
setup, where tracking register numbers and lifetimes by hand is error-prone.

You still write every executed instruction. SA lets you name register values,
fix them to physical registers when required, and state where their lifetimes
end. It checks supported instruction forms, operand widths, initialization,
control flow, register allocation, layouts, and compile-time assertions. It
does not insert moves, spills, stack operations, or calling conventions.
GNU Assembler handles the emitted source; assembling and linking are separate.
The command is `scoped-asm` after installation or `build/scoped-asm` in this
checkout.

Use `.sah` headers for shared `const`, `struct`, `bits`, `assert`, and SA macro
declarations. `#include "device.sah"` imports a header once per root program,
even if several source files include it. Header declarations are available
throughout that program. The header itself contributes no text to the
generated GAS file; calling one of its SA macros emits the macro's checked
instructions at that call site. A `.sah` file may include other `.sah` files,
but it cannot contain standalone instructions, labels, register variables,
GAS directives, or `.sa` includes. Regular `.sa` includes insert source at
each include site and remain repeatable.

```asm
.section .text.boot, "ax"
.global _start

reg u64 next_tick @x0
reg u64 current_tick
_start:
    mov current_tick, #7
    add next_tick, current_tick, #1
    forget current_tick, next_tick
```

This emits `mov x1, #7` and `add x0, x1, #1` in the same order. The `reg`
and `forget` lines produce no instructions. The exact register chosen for an
automatic variable is determined by the whole program; use `@xN` when the
physical register is part of your contract.

## Structures and bitfields

`struct` computes byte offsets; `bits` computes bit positions and masks.
Neither declaration allocates storage. References such as
`PacketHeader.status` and `PacketFlags.ready.shift` use the computed constants
directly in instructions.

```asm
struct PacketHeader:
    length: u32
    status: u32
END PacketHeader

bits PacketFlags : u32:
    ready: 0
    kind: 4..6
    kind.DATA = 3
END PacketFlags

assert offsetof(PacketHeader.status) == 4
assert PacketFlags.kind.DATA.bits == 0x30

.section .text.boot, "ax"
.global _start
entry _start:
    reg u64 packet_address @x0 in
END _start

reg u32 packet_status_word
wait_for_packet:
    ldr packet_status_word, [packet_address, PacketHeader.status]
    tbz packet_status_word, #PacketFlags.ready.shift, wait_for_packet
    and @w2, packet_status_word, #PacketFlags.kind.mask
```

Here `PacketHeader.status` is a byte offset of 4, while
`PacketFlags.ready.shift` is bit 0. `PacketFlags.kind.mask` selects bits 4-6;
`PacketFlags.kind.DATA.bits` places the value 3 in that field.

## Build and use

Building requires a C++20 compiler, Boost.Multiprecision headers, and GNU
Make. The tests require Python 3. An AArch64 GNU assembler can assemble the
output.

```sh
make -j8
build/scoped-asm examples/loop.sa --check
build/scoped-asm examples/loop.sa -o loop.s
aarch64-none-elf-as loop.s -o loop.o
make test
```

`make install` installs `scoped-asm` to `/usr/local/bin` and replaces an older
copy at that path. Choose another location with `PREFIX`, for example
`make install PREFIX="$HOME/.local"`; ensure its `bin` directory is on
`PATH`. Use the same `PREFIX` with `make uninstall` to remove that executable.
`DESTDIR` can stage either operation under another root.

`--check` validates without writing GAS. `--report-registers`,
`--report-lifetimes`, and `--report-cfg` explain SA's analysis;
`--diagnostics=json` and `--semantic-json` are available for tools.

## Learn from examples

| Example | What it shows |
| --- | --- |
| [loop.sa](examples/loop.sa) | Physical registers and a branch |
| [registers.sa](examples/registers.sa) | Named and fixed registers, views, scopes, `rename`, `forget` |
| [control_flow.sa](examples/control_flow.sa) | Entry values, named flags, scoped labels, bit branches |
| [local_call.sa](examples/local_call.sa) | Direct `bl` and `ret` in the same scope |
| [layouts.sa](examples/layouts.sa) | Constants, structs, bitfields, assertions, data directives |
| [source_expansion.sa](examples/source_expansion.sa) | SA macros, conditional source, repetition |
| [gas_macros.sa](examples/gas_macros.sa) | GAS macros and section stack |
| [aarch64_forms.sa](examples/aarch64_forms.sa) | Memory, bit, shift, system register, and other instruction forms |
| [system_registers.sa](examples/system_registers.sa) | EL2 system registers and a linker script symbol |
| [includes/main.sa](examples/includes/main.sa) | `#include` and an included file's `extern` contract |
| [headers/main.sa](examples/headers/main.sa) | Import-once `.sah` declarations and an SA macro expanded at its call site |

Some examples assume a valid memory address or a linker script symbol. They
are meant to be transpiled and assembled, not run as standalone firmware.

For the full syntax and the limits of local calls and opaque GAS macros, read
[Scoped Assembly in 10 minutes](docs/index.html). The VS Code/VSCodium
extension in [editor/](editor/) provides diagnostics, GAS preview, lifetime
graphs, and register allocation. `make vsix` packages it with the local
transpiler.
