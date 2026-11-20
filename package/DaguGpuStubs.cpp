/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Link adapters for the four GPU probe entry points NativeUfs.cpp calls.
 *
 * drivers/ShengUfs is a submodule and is left untouched.  Its NativeUfs.cpp declares the
 * four entries as weak imports, but ld64 still reports them as undefined when the
 * executable links, because a static kernel link does not resolve undefined weak
 * references to zero the way a dylib does.  With the old probes removed those four
 * definitions no longer exist, so this file supplies them.
 *
 * The signatures are copied from drivers/ShengUfs/NativeUfs.cpp:3130-3144, where all four
 * are called as `void f(void)`.
 *
 * Only dagu_gmu_probe_run does anything: it forwards to the vendored SM8250 platform kit's
 * entry, which is gated by `dagu-a650=<0|1|2>` and defaults to off (the kit's entry itself
 * reads the boot arg).  The other three stay empty on purpose - nothing calls them any
 * more, they exist only to satisfy the link. */

extern "C" void dagu_a650_gmu_run(void);

extern "C" void dagu_gpu_probe_run(void)
{
	/* Retired with package/DaguGpuProbe.cpp; kept only for NativeUfs' link dependency. */
}

extern "C" void dagu_gpu_power_probe_run(void)
{
	/* Retired with package/DaguGpuPowerProbe.cpp; kept only for the link dependency. */
}

extern "C" void dagu_gpu_smmu_probe_run(void)
{
	/* Retired with package/DaguGpuSmmuProbe.cpp; kept only for the link dependency. */
}

extern "C" void dagu_gmu_probe_run(void)
{
	/* The kit's own door. dagu_a650_gmu_run() reads `dagu-a650` and returns immediately
	 * when it is 0, so an unmodified boot still never touches the GPU. */
	dagu_a650_gmu_run();
}
