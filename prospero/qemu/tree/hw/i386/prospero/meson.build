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

opus_dep = dependency('opus', required: false, static: true)
if opus_dep.found()
  prospero_opus = [declare_dependency(compile_args: ['-DPROSPERO_HAVE_OPUS'],
                                      dependencies: opus_dep)]
else
  prospero_opus = []
endif

# LibAtrac9 (libatrac9/, MIT) for the AJM's ATRAC9 decoder: a library of its
# own, as it is not written to QEMU's warning set.
atrac9_lib = static_library('prospero-atrac9', files(
  'libatrac9/band_extension.c',
  'libatrac9/bit_allocation.c',
  'libatrac9/bit_reader.c',
  'libatrac9/decinit.c',
  'libatrac9/decoder.c',
  'libatrac9/huffCodes.c',
  'libatrac9/imdct.c',
  'libatrac9/quantization.c',
  'libatrac9/scale_factors.c',
  'libatrac9/tables.c',
  'libatrac9/unpack.c',
  'libatrac9/utility.c',
), c_args: ['-w'], build_by_default: false)
prospero_atrac9 = declare_dependency(link_with: atrac9_lib)

i386_ss.add(when: 'CONFIG_PROSPERO', if_true: [files(
  'machine.c',
  'hv.c',
  'psp.c',
  'titania.c',
  'mp4.c',
  'gpu.c',
  'acv.c',
  'acv_wave.c',
  'acv_vec.c',
  'acv_fast.c',
  'ajm_acp.c',
  'ajm_celt.c',
  'ajm_at9.c',
  'gpu_engine.c',
  'gpu_sdma.c',
  'gpu_vcn.c',
  'gpu_vcn_dec.c',
  'gpu_vcn_d3d11.c',
  'gpu_capture.c',
  'gpu_film_rec.c',
  'gpu_cp.c',
  'gpu_dirty.c',
  'gpu_owed.c',
  'gpu_shader.c',
  'gpu_surface.c',
  'rdna_ir.c',
  'rdna_spirv.c',
  'gpu_vulkan.c',
  'gpu_vk_draw.c',
  'gpu_vk_detile.c',
  'gpu_vk_guest.c',
  'gpu_vk_ms.c',
  'gpu_vk_pipeline_key.c',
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
  'azalia.c',
  'hv_iommu.c',
  'salina_sflash.c',
  'salina_ahci.c',
  'salina_xhci.c',
  'prospero_pad.c',
  'prospero_xinput.c',
  'usb_dualsense.c',
  'salina_emc.c',
  'salina_gbe.c',
  'mp4_fw.c',
), prospero_atrac9] + vulkan_inc_deps + prospero_opus + (sdl.found() ? [sdl] : []))
