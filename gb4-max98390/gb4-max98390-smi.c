// SPDX-License-Identifier: GPL-2.0-only
/*
 * Out-of-tree stand-in for serial-multi-instantiate on the Samsung Galaxy
 * Book4 Pro 14" (940XGK).
 *
 * The ACPI device MAX98390 lists four I2cSerialBus resources, but without an
 * entry in ignore_serial_bus_ids[] (drivers/acpi/scan.c, built in) the ACPI
 * core only creates a client for the first one ("i2c-MAX98390:00"). This
 * driver binds to that client (so udev loads it as soon as the I2C adapter
 * is up), then replaces it from a work item with four clients named like
 * serial-multi-instantiate would ("i2c-MAX98390:00-max98390-hda.N"). On
 * unload the original client is restored. Upstream this is replaced by the
 * scan.c and serial-multi-instantiate entries.
 */

#include <linux/acpi.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define GB4_TYPE	"max98390-hda"
#define GB4_NUM_AMPS	4

static struct acpi_device *gb4_adev;
static struct i2c_client *gb4_acpi_client;
static struct i2c_client *gb4_clients[GB4_NUM_AMPS];

static void gb4_smi_remove_clients(void)
{
	int i;

	for (i = GB4_NUM_AMPS - 1; i >= 0; i--) {
		i2c_unregister_device(gb4_clients[i]);
		gb4_clients[i] = NULL;
	}
}

/* Recreate the client the ACPI core enumerated at boot ("i2c-MAX98390:00") */
static void gb4_smi_restore_acpi_client(void)
{
	struct i2c_board_info info = {};
	struct i2c_client *client;

	strscpy(info.type, acpi_dev_name(gb4_adev), sizeof(info.type));
	info.dev_name = acpi_dev_name(gb4_adev);
	/* i2c_acpi_register_device() sets the companion; restore it too */
	info.fwnode = acpi_fwnode_handle(gb4_adev);
	client = i2c_acpi_new_device_by_fwnode(acpi_fwnode_handle(gb4_adev), 0, &info);
	if (IS_ERR(client))
		pr_warn("gb4-max98390-smi: failed to restore ACPI client: %ld\n",
			PTR_ERR(client));
}

static void gb4_smi_work_fn(struct work_struct *work)
{
	struct fwnode_handle *fwnode = acpi_fwnode_handle(gb4_adev);
	char name[32];
	int i, ret;

	i2c_unregister_device(gb4_acpi_client);
	gb4_acpi_client = NULL;

	for (i = 0; i < GB4_NUM_AMPS; i++) {
		struct i2c_board_info info = {};

		strscpy(info.type, GB4_TYPE, sizeof(info.type));
		snprintf(name, sizeof(name), "%s-%s.%d", acpi_dev_name(gb4_adev), GB4_TYPE, i);
		info.dev_name = name;

		gb4_clients[i] = i2c_acpi_new_device_by_fwnode(fwnode, i, &info);
		if (IS_ERR(gb4_clients[i])) {
			ret = PTR_ERR(gb4_clients[i]);
			gb4_clients[i] = NULL;
			pr_err("gb4-max98390-smi: client %d: %d\n", i, ret);
			gb4_smi_remove_clients();
			return;
		}
	}

	pr_info("gb4-max98390-smi: instantiated %d %s clients\n", GB4_NUM_AMPS, GB4_TYPE);
}

static DECLARE_WORK(gb4_smi_work, gb4_smi_work_fn);

static int gb4_smi_probe(struct i2c_client *client)
{
	struct acpi_device *adev = ACPI_COMPANION(&client->dev);

	/* Only the boot-time client; ours (and anything else) go elsewhere */
	if (!adev || strcmp(dev_name(&client->dev) + strlen("i2c-"), acpi_dev_name(adev)))
		return -ENODEV;
	if (gb4_adev)
		return -EBUSY;

	gb4_adev = acpi_dev_get(adev);
	gb4_acpi_client = client;
	schedule_work(&gb4_smi_work);
	return 0;
}

static const struct acpi_device_id gb4_smi_acpi_match[] = {
	{ "MAX98390", 0 },
	{ }
};
MODULE_DEVICE_TABLE(acpi, gb4_smi_acpi_match);

static struct i2c_driver gb4_smi_driver = {
	.driver = {
		.name			= "gb4-max98390-smi",
		.acpi_match_table	= gb4_smi_acpi_match,
	},
	.probe	= gb4_smi_probe,
};

static int __init gb4_smi_init(void)
{
	return i2c_add_driver(&gb4_smi_driver);
}

static void __exit gb4_smi_exit(void)
{
	cancel_work_sync(&gb4_smi_work);
	i2c_del_driver(&gb4_smi_driver);
	if (!gb4_adev)
		return;
	if (!gb4_acpi_client) {
		gb4_smi_remove_clients();
		gb4_smi_restore_acpi_client();
	}
	acpi_dev_put(gb4_adev);
}

module_init(gb4_smi_init);
module_exit(gb4_smi_exit);

MODULE_DESCRIPTION("MAX98390 multi-instantiate stand-in for Samsung Galaxy Book4 Pro 14");
MODULE_LICENSE("GPL");
