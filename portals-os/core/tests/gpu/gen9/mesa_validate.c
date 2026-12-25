/*
 * mesa_validate.c - runs the EU validator of a Mesa source tree over the
 * kernels our compiler emitted (it knows the register region, type and
 * message restrictions of each generation, from years of real hardware).
 * Only linked against a separate Mesa build when external.sh finds one; no
 * Mesa code is part of Portals.
 */
#include <stdio.h>
#include <stdlib.h>
#include "brw_eu.h"
#include "brw_disasm_info.h"
#include "dev/intel_device_info.h"
int main(int argc, char **argv)
{
    struct intel_device_info dev; struct brw_isa_info isa;
    if (argc < 3 || !intel_get_device_info_from_pci_id((int)strtol(argv[1], NULL, 16), &dev)) return 2;
    brw_init_isa_info(&isa, &dev);
    int bad = 0;
    for (int i = 2; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb"); static char buf[1 << 20];
        if (!f) return 2;
        int n = (int)fread(buf, 1, sizeof buf, f); fclose(f);
        struct disasm_info *d = disasm_initialize(&isa, NULL);
        disasm_new_inst_group(d, 0); disasm_new_inst_group(d, n);
        if (!brw_validate_instructions(&isa, buf, 0, n, d)) { bad++; if (bad <= 6) { printf("%s:\n", argv[i]); dump_assembly(buf, 0, n, d, NULL); } }
        ralloc_free(d);
    }
    printf("%d kernels, %d rejected\n", argc - 2, bad);
    return bad != 0;
}
