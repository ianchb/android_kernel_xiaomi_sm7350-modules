// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_wakeup.h>
#include <linux/soc/qcom/mdt_loader.h>

#include "msm_vidc_firmware.h"

#define VENUS_PAS_ID 9

static bool msm_vidc_valid_mdt(const struct firmware *fw)
{
	const Elf32_Ehdr *ehdr;

	if (fw->size < sizeof(*ehdr))
		return false;
	ehdr = (const Elf32_Ehdr *)fw->data;

	return !memcmp(ehdr->e_ident, ELFMAG, SELFMAG) &&
		ehdr->e_ident[EI_CLASS] == ELFCLASS32 &&
		ehdr->e_ident[EI_DATA] == ELFDATA2LSB &&
		ehdr->e_phoff == sizeof(*ehdr) &&
		ehdr->e_phentsize == sizeof(Elf32_Phdr) &&
		ehdr->e_phnum <= (fw->size - sizeof(*ehdr)) / sizeof(Elf32_Phdr);
}

int msm_vidc_boot_firmware(struct device *dev, const char *name)
{
	const struct firmware *fw;
	struct device_node *region;
	struct resource res;
	char path[64];
	void *base;
	ssize_t image_size;
	int ret;

	if (!name || !*name ||
	    snprintf(path, sizeof(path), "%s.mdt", name) >= sizeof(path))
		return -EINVAL;

	region = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!region)
		return -EINVAL;
	ret = of_address_to_resource(region, 0, &res);
	of_node_put(region);
	if (ret)
		return ret;
	if (!(res.flags & IORESOURCE_MEM) || !resource_size(&res))
		return -EINVAL;

	ret = request_firmware(&fw, path, dev);
	if (ret)
		return ret;

	if (!msm_vidc_valid_mdt(fw)) {
		ret = -EINVAL;
		goto release;
	}

	image_size = qcom_mdt_get_size(fw);
	if (image_size <= 0 || image_size > resource_size(&res)) {
		ret = image_size < 0 ? image_size : -EINVAL;
		goto release;
	}
	base = memremap(res.start, resource_size(&res), MEMREMAP_WC);
	if (!base) {
		ret = -ENOMEM;
		goto release;
	}

	pm_stay_awake(dev);
	ret = qcom_mdt_load(dev, fw, path, VENUS_PAS_ID, base, res.start,
			    resource_size(&res), NULL);
	if (!ret)
		ret = qcom_scm_pas_auth_and_reset(VENUS_PAS_ID);
	pm_relax(dev);

	memunmap(base);
release:
	release_firmware(fw);
	return ret;
}

int msm_vidc_shutdown_firmware(void)
{
	return qcom_scm_pas_shutdown(VENUS_PAS_ID);
}
