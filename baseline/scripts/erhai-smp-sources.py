"""Apply the OPD2413's 24-bit CPU affinity to the tested source-kernel inputs."""


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unexpected SMP source around {old!r}")
    return source.replace(old, new, 1)


def reset(source):
    source = replace_once(
        source, "#if HAS_CLUSTER || defined(BCM2837)\n\tand\t\tx0, x15, #0xFFFF",
        "#if defined(BCM2837)\n\tand\t\tx0, x15, #0xFFFFFF\t// Erhai: retain Aff2 for the second cluster\n"
        "#elif HAS_CLUSTER\n\tand\t\tx0, x15, #0xFFFF",
    )
    return replace_once(
        source, "#if XNU_EARLY_BOOT_PROGRESS\n\tadrp x0, EXT(early_boot_progress_vectors)@page\n"
                "\tadd x0, x0, EXT(early_boot_progress_vectors)@pageoff\n\tadd x0, x0, x22",
        "#if XNU_EARLY_BOOT_PROGRESS\n"
        "#if defined(BCM2837)\n"
        "\tcbz x21, 2f\n"
        "\tadrp x0, EXT(ExceptionVectorsBase)@page\n"
        "\tadd x0, x0, EXT(ExceptionVectorsBase)@pageoff\n"
        "\tadd x0, x0, x22\n\tsub x0, x0, x23\n"
        "\tmsr VBAR_EL1, x0\n\tisb\n\tb 3f\n2:\n"
        "#endif\n"
        "\tadrp x0, EXT(early_boot_progress_vectors)@page\n"
        "\tadd x0, x0, EXT(early_boot_progress_vectors)@pageoff\n\tadd x0, x0, x22",
    ).replace("\tbl EXT(early_boot_progress_mmu_on)\n\tmov lr, x28\n#endif",
              "\tbl EXT(early_boot_progress_mmu_on)\n\tmov lr, x28\n3:\n#endif", 1)


def topology(source):
    return replace_once(
        source, "\tphys_id &= MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;",
        "#if defined(BCM2837)\n"
        "\tphys_id &= MPIDR_AFF2_MASK | MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;\n"
        "#else\n\tphys_id &= MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;\n#endif",
    )


def fiq(source):
    anchor = '\t// We only care about aff1 and aff0\n'
    source = replace_once(
        source, anchor,
        "#if defined(BCM2837)\n"
        "\tconst uint32_t affinity_mask = MPIDR_AFF2_MASK | MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;\n"
        "#else\n\tconst uint32_t affinity_mask = MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;\n#endif\n",
    )
    if source.count("& (MPIDR_AFF1_MASK | MPIDR_AFF0_MASK)") != 2:
        raise ValueError("Unexpected GIC redistributor matching")
    return source.replace("& (MPIDR_AFF1_MASK | MPIDR_AFF0_MASK)", "& affinity_mask")


def boot_progress(source):
    source = replace_once(
        source, "    early_boot_stage = 5;\n    boot_progress_stage",
        "    early_boot_stage = 5;\n"
        "    /* Defer screen writes until early_boot_progress_vm_ready maps the framebuffer. */\n"
        "    framebuffer = 0;\n    barrier();\n    boot_progress_stage",
    )
    old = "void early_boot_progress_fatal(boot_args *args, uint64_t esr, uint64_t elr, " \
          "uint64_t far, uint64_t spsr, uint64_t stage)"
    new = old.removesuffix(")").replace("progress_fatal(", "progress_fatal_smp(") + ", uint64_t lr, uint64_t x2)"
    source = replace_once(source, old + "\n{", new + ";\n" + new + "\n{")
    return replace_once(source, '    if (framebuffer) panic_footer("HALTED: no software reboot");',
                        '    value_raw("LR_EL1", lr); value_raw("X2_EL1", x2);\n'
                        '    if (framebuffer) panic_footer("HALTED: no software reboot");')


def exception_entry(source):
    source = replace_once(source, "Lfatal:\n    msr daifset, #15\n",
                          "Lfatal:\n    msr daifset, #15\n    mov x6, x30\n    mov x7, x2\n")
    return replace_once(source, "bl _early_boot_progress_fatal\n", "bl _early_boot_progress_fatal_smp\n")


def cpu_driver(source):
    source = replace_once(source, "(mpidr & 0xffff) != (affinity & 0xffff)",
                          "(mpidr & 0xffffff) != (affinity & 0xffffff)")
    source = replace_once(
        source,
        "if (gSpiIpi) { spiIpiSend (gDist, static_cast<uint32_t> ((aff >> 8) & 7)); return; }",
        "if (gSpiIpi) {\n"
        "    const int id = ml_get_cpu_number (static_cast<uint32_t> (aff));\n"
        "    if (id >= 0 && id < ARMCPU_SMP_SLOTS) { spiIpiSend (gDist, static_cast<uint32_t> (id)); }\n"
        "    return;\n  }",
    )
    source = replace_once(source, "armcpu_smp_running = armcpu_smp_running + 1;",
                          "__atomic_add_fetch (&armcpu_smp_running, 1, __ATOMIC_RELAXED);")
    source = replace_once(source, "volatile uint32_t armcpu_smp_requested",
                          "volatile uint32_t armcpu_smp_timer_mask, armcpu_smp_ipi_mask;\n"
                          "volatile uint32_t armcpu_smp_requested")
    source = replace_once(source, "armcpu_timer_interrupts = armcpu_timer_interrupts + 1;",
                          "armcpu_timer_interrupts = armcpu_timer_interrupts + 1;\n"
                          "      __atomic_fetch_or (&armcpu_smp_timer_mask, 1U << logicalId, __ATOMIC_RELAXED);")
    marker = "armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;"
    if source.count(marker) != 2:
        raise ValueError("Unexpected IPI interrupt handlers")
    return source.replace(marker, marker + "\n"
                          "      __atomic_fetch_or (&armcpu_smp_ipi_mask, 1U << logicalId, __ATOMIC_RELAXED);")
