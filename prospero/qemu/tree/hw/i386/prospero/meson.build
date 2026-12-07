# SPDX-License-Identifier: GPL-2.0-or-later
vulkan_dep = dependency('vulkan', required: false)
vulkan_inc_deps = []
if vulkan_dep.found()
  vulkan_inc_deps = [vulkan_dep.partial_dependency(includes: true)]
else
  vk_sdk = run_command(python, '-c', 'import os; print(os.environ.get("VULKAN_SDK", ""))', check: false).stdout().strip()
  if vk_sdk != '' and fs.is_dir(vk_sdk / 'Include')
    vulkan_inc_deps = [declare_dependency(compile_args: ['-I' + (vk_sdk / 'Include')])]
  endif
endif

i386_ss.add(when: 'CONFIG_PROSPERO', if_true: [files(
  'machine.c',
  'hv.c',
  'psp.c',
  'titania.c',
  'mp4.c',
  'gpu.c',
  'gpu_engine.c',
  'gpu_sdma.c',
  'gpu_cp.c',
  'gpu_shader.c',
  'gpu_surface.c',
  'rdna_ir.c',
  'rdna_spirv.c',
  'gpu_vulkan.c',
  'gpu_vk_draw.c',
  'gpu_tess.c',
  'dcn.c',
  'fabric.c',
  'rc.c',
  'ecam.c',
  'titania_pcie.c',
  'titania_ftl.c',
  'openfw_nand.c',
  'psp_pci.c',
  'sbl_hle.c',
  'titania_glue.c',
  'regfn.c',
  'hv_iommu.c',
  'salina_sflash.c',
  'salina_ahci.c',
  'salina_xhci.c',
  'salina_emc.c',
  'salina_gbe.c',
  'mp4_fw.c',
)] + vulkan_inc_deps)
