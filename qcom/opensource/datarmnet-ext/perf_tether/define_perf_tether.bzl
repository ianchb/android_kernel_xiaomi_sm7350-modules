load("//vendor/xiaomi/sm7350:kleaf-scripts/dist.bzl", "copy_to_dist_dir")
load("//build/kernel/kleaf:kernel.bzl", "ddk_module")

def define_perf_tether(target, variant):
    kernel_build_variant = "{}_{}".format(target, variant)
    include_base = "../../../{}".format(native.package_name())

    deps_perf_tether = select({
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_true": ["//vendor/xiaomi/sm7350:all_headers"],
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_false": ["//msm-kernel:all_headers"],
    })

    kernel_build = select({
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_true": "//vendor/xiaomi/sm7350:{}_base_kernel".format(kernel_build_variant),
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_false": "//msm-kernel:{}".format(kernel_build_variant),
    })

    ddk_module(
        name = "{}_perf_tether".format(kernel_build_variant),
        out = "rmnet_perf_tether.ko",
        srcs = [
            "rmnet_perf_tether_main.c",
        ],
        kernel_build = kernel_build,
        deps = deps_perf_tether + [
            "//vendor/xiaomi/sm7350-modules/qcom/opensource/datarmnet:{}_rmnet_core".format(kernel_build_variant),
            "//vendor/xiaomi/sm7350-modules/qcom/opensource/datarmnet:rmnet_core_headers",
        ],
        copts = ["-Wno-misleading-indentation"],
    )

    copy_to_dist_dir(
        name = "{}_datarment-ext_dist".format(kernel_build_variant),
        data = [
            ":{}_perf_tether".format(kernel_build_variant),
        ],
        dist_dir = "out/target/product/{}/dlkm/lib/modules/".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
    )
