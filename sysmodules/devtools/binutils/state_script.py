"""Generate the libnx script with a separate writable GNU ld state range."""
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
script = source.read_text()
inputs = ["*ld-core.o"]
sections = ".data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON"
state = "\n".join(f"        {name}({sections})" for name in inputs)
anchor = "\t.data :\n"
if script.count(anchor) != 1:
    raise SystemExit("libnx linker script does not contain the expected writable section")
script = script.replace(anchor, f"""
    /* Put the reset range after libnx's runtime read-only boundary. */
    .kumo_ld_state : ALIGN(16)
    {{
        HIDDEN(__kumo_ld_state_begin = .);
{state}
        HIDDEN(__kumo_ld_state_end = .);
    }} :data
    ASSERT(__kumo_ld_state_begin >= __data_start, "GNU ld state lies in RELRO")

    /* Linker-owned TLS would escape the snapshot. */
    .kumo_ld_tls :
    {{
{chr(10).join(f'        {name}(.tdata .tdata.* .tbss .tbss.*)' for name in inputs)}
    }} :data
    ASSERT(SIZEOF(.kumo_ld_tls) == 0, "GNU ld contains unsnapshotted TLS")

{anchor}""")
output.write_text(script)
