load(":securemsm_kernel.bzl", "define_target_variant_modules")

def define_shikra_tiny():
    for variant in ["consolidate", "perf"]:
        define_target_variant_modules(
            target = "shikra_tiny",
            variant = variant,
            modules = [
                "smcinvoke_dlkm",
                "tz_log_dlkm",
                "qseecom_dlkm",
                "qrng_dlkm",
                "tmecom-intf_dlkm",
                "si_core_test",
                "tornado_mod",
            ],
            extra_options = [
                "CONFIG_QCOM_SI_CORE_TEST",
                "CONFIG_QCOM_SMCINVOKE",
                "CONFIG_QSEECOM_COMPAT",
                "CONFIG_QCOM_SI_CORE",
                "CONFIG_TZLOG_TIME_CONSOLIDATE",
            ],
        )
