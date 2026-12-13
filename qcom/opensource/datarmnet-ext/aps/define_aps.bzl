load("//vendor/xiaomi/sm7350:kleaf-scripts/dist.bzl", "copy_to_dist_dir")
load("//build/kernel/kleaf:kernel.bzl", "ddk_module")

def define_aps(target, variant):
    kernel_build_variant = "{}_{}".format(target, variant)
    include_base = "../../../{}".format(native.package_name())

    deps_aps = select({
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_true": ["//vendor/xiaomi/sm7350:all_headers"],
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_false": ["//msm-kernel:all_headers"],
    })

    kernel_build = select({
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_true": "//vendor/xiaomi/sm7350:{}_base_kernel".format(kernel_build_variant),
	"//vendor/xiaomi/sm7350/qcom_build_extensions:qtisocrepo_false": "//msm-kernel:{}".format(kernel_build_variant),
    })

    ddk_module(
        name = "{}_aps".format(kernel_build_variant),
        out = "rmnet_aps.ko",
        srcs = [
            "rmnet_aps_genl.c",
            "rmnet_aps_main.c",
            "rmnet_aps.h",
            "rmnet_aps_genl.h",
        ],
        kernel_build = kernel_build,
        deps = deps_aps + [
	    ":include_headers",
            "//vendor/xiaomi/sm7350-modules/qcom/opensource/datarmnet:{}_rmnet_core".format(kernel_build_variant),
            "//vendor/xiaomi/sm7350-modules/qcom/opensource/datarmnet:rmnet_core_headers",
        ],
        copts = ["-Wno-misleading-indentation"],
        includes = ["include"],
    )

    copy_to_dist_dir(
        name = "{}_datarment-ext_dist".format(kernel_build_variant),
        data = [
            ":{}_aps".format(kernel_build_variant),
        ],
        dist_dir = "out/target/product/{}/dlkm/lib/modules/".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
    )
