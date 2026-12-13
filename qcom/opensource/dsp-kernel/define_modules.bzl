# TODO
# Add ddk module definition for frpc-trusted driver
load("//vendor/xiaomi/sm7350:kleaf-scripts/dist.bzl", "copy_to_dist_dir")

load(
    "//build/kernel/kleaf:kernel.bzl",
    "ddk_headers",
    "ddk_module",
    "kernel_module",
    "kernel_modules_install",
)

def define_modules(target, variant, load_cdsp):
    kernel_build_variant = "{}_{}".format(target, variant)

    data = [
        ":{}_frpc-adsprpc".format(kernel_build_variant),]
    if load_cdsp == "yes":
        data += [
        ":{}_cdsp-loader".format(kernel_build_variant),
        ]

    kernel_build = select({
        "//vendor/xiaomi/sm7350:socrepo_true": "//vendor/xiaomi/sm7350:{}_base_kernel".format(kernel_build_variant),
        "//vendor/xiaomi/sm7350:socrepo_false": "//msm-kernel:{}".format(kernel_build_variant),
    })
    ddk_deps = select({
        "//vendor/xiaomi/sm7350:socrepo_true":[
            "//vendor/xiaomi/sm7350:all_headers",
            "//vendor/xiaomi/sm7350:{}/drivers/firmware/qcom/qcom-scm".format(kernel_build_variant),
            "//vendor/xiaomi/sm7350:{}/drivers/soc/qcom/mem_buf/mem_buf_dev".format(kernel_build_variant),
            "//vendor/xiaomi/sm7350:{}/drivers/soc/qcom/pdr_interface".format(kernel_build_variant),
        ],
        "//vendor/xiaomi/sm7350:socrepo_false": ["//msm-kernel:all_headers"],
    })

    # Path to dsp folder from vendor/xiaomi/sm7350/include/trace directory
    trace_include_path = "../../../{}/dsp".format(native.package_name())

    ddk_module(
        name = "{}_frpc-adsprpc".format(kernel_build_variant),
        kernel_build = kernel_build,
        deps = ddk_deps,
        srcs = [
            "dsp/fastrpc.c",
            "dsp/fastrpc_rpmsg.c",
            "dsp/fastrpc_shared.h",
            "dsp/fastrpc_trace.h"
        ],
        local_defines = ["DSP_TRACE_INCLUDE_PATH={}".format(trace_include_path)],
        out = "frpc-adsprpc.ko",
        hdrs = [
            "include/uapi/misc/fastrpc.h",
            "include/linux/fastrpc.h"
        ],
        includes = [
            "include/linux",
            "include/uapi",
        ],
    )

    if load_cdsp == "yes":
        ddk_module(
             name = "{}_cdsp-loader".format(kernel_build_variant),
             kernel_build = "//msm-kernel:{}".format(kernel_build_variant),
             deps = ["//msm-kernel:all_headers"],
             srcs = ["dsp/cdsp-loader.c"],
             out = "cdsp-loader.ko",
        )

    copy_to_dist_dir(
        name = "{}_dsp-kernel_dist".format(kernel_build_variant),
        data = data,
        dist_dir = "out/target/product/{}/dlkm/lib/modules/".format(target),
        flat = True,
        wipe_dist_dir = False,
        allow_duplicate_filenames = False,
        mode_overrides = {"**/*": "644"},
    )
