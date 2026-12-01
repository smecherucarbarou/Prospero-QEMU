/* SPDX-License-Identifier: GPL-2.0-or-later */
    /* Diagnostic only: the actual native helper value, before register writes.
     * Uses the existing explicitly enabled Sony CPU compatibility property.
     */
    if (env_archcpu(env)->ps5lab_sony_msr) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "PS5LAB_NATIVE_RDTSC rip=%016" PRIx64 " value=%016" PRIx64 "\n",
                      (uint64_t)env->eip, val);
    }
