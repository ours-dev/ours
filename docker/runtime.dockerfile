# Boots ours under QEMU, for someone with Docker and nothing else. The disk and
# the firmware come from `python3 tools/ours.py package`, which builds the
# context this is run in.
#
#   docker run -it --rm ours:dev        Ctrl-A x leaves QEMU
#
# Design: .agents/tasks/ours-cli/DESIGN.md.
FROM debian:trixie-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends qemu-system-x86 \
    && rm -rf /var/lib/apt/lists/*

COPY code.fd vars.fd esp.img /ours/

# The machine of scripts/qemu_boot.py. Arguments to `docker run` are added to
# QEMU's.
ENTRYPOINT ["qemu-system-x86_64", \
    "-M", "q35", "-cpu", "Nehalem", "-m", "512", "-smp", "4", \
    "-no-reboot", "-nographic", \
    "-drive", "if=pflash,format=raw,unit=0,readonly=on,file=/ours/code.fd", \
    "-drive", "if=pflash,format=raw,unit=1,file=/ours/vars.fd", \
    "-drive", "format=raw,file=/ours/esp.img", \
    "-serial", "mon:stdio"]
