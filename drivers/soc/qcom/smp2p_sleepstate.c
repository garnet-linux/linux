// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tell a remote processor over SMP2P whether the application processor is
 * awake.
 *
 * The sensor firmware on the ADSP of some Qualcomm SoCs reads an SMP2P entry
 * named "sleepstate" from the application processor to learn whether the
 * application processor is awake, and while it is asleep holds back data that
 * would otherwise wake it. The entry is created by the SMP2P driver from the
 * device tree; this driver sets its awake bit at probe, clears it when the
 * system is about to suspend and sets it again on resume.
 */

#include <linux/bits.h>
#include <linux/limits.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/suspend.h>

struct smp2p_sleepstate {
	struct qcom_smem_state *state;
	u32 awake;
	struct notifier_block pm_nb;
};

static int smp2p_sleepstate_pm_notify(struct notifier_block *nb,
				      unsigned long event, void *unused)
{
	struct smp2p_sleepstate *ss = container_of(nb, struct smp2p_sleepstate, pm_nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		qcom_smem_state_update_bits(ss->state, ss->awake, 0);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		qcom_smem_state_update_bits(ss->state, ss->awake, ss->awake);
		break;
	}

	return NOTIFY_DONE;
}

static int smp2p_sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct smp2p_sleepstate *ss;
	unsigned int bit;
	int ret;

	ss = devm_kzalloc(dev, sizeof(*ss), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;

	ss->state = devm_qcom_smem_state_get(dev, NULL, &bit);
	if (IS_ERR(ss->state))
		return dev_err_probe(dev, PTR_ERR(ss->state),
				     "failed to get smem state\n");
	if (bit >= 32)
		return dev_err_probe(dev, -EINVAL, "invalid awake bit %u\n", bit);
	ss->awake = BIT(bit);

	/* Run ahead of every other PM notifier, as downstream does. */
	ss->pm_nb.notifier_call = smp2p_sleepstate_pm_notify;
	ss->pm_nb.priority = INT_MAX;
	ret = register_pm_notifier(&ss->pm_nb);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, ss);

	return qcom_smem_state_update_bits(ss->state, ss->awake, ss->awake);
}

static void smp2p_sleepstate_remove(struct platform_device *pdev)
{
	struct smp2p_sleepstate *ss = platform_get_drvdata(pdev);

	unregister_pm_notifier(&ss->pm_nb);
	qcom_smem_state_update_bits(ss->state, ss->awake, 0);
}

static const struct of_device_id smp2p_sleepstate_of_match[] = {
	{ .compatible = "qcom,smp2p-sleepstate" },
	{}
};
MODULE_DEVICE_TABLE(of, smp2p_sleepstate_of_match);

static struct platform_driver smp2p_sleepstate_driver = {
	.probe = smp2p_sleepstate_probe,
	.remove = smp2p_sleepstate_remove,
	.driver = {
		.name = "qcom-smp2p-sleepstate",
		.of_match_table = smp2p_sleepstate_of_match,
	},
};
module_platform_driver(smp2p_sleepstate_driver);

MODULE_DESCRIPTION("Qualcomm SMP2P sleep state");
MODULE_LICENSE("GPL");
