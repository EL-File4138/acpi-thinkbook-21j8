// SPDX-License-Identifier: GPL-2.0-only

#include <linux/dmi.h>
#include <linux/acpi.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/wmi.h>

#define THINKBOOK_FAN_WMI_GUID "777B54E3-DDDC-4B2C-8B88-68A26A8835D0"
#define THINKBOOK_MBV_WMI_GUID "033D22A2-8254-46B8-BB7B-59C488C96A3F"

enum thinkbook_policy_field {
	THINKBOOK_POLICY_FCMO,
	THINKBOOK_POLICY_SUBE,
	THINKBOOK_POLICY_CICF,
	THINKBOOK_POLICY_CICM,
	THINKBOOK_POLICY_VMMC,
	THINKBOOK_POLICY_SMMC,
	THINKBOOK_POLICY_FCAP,
	THINKBOOK_POLICY_COUNT,
};

struct thinkbook_wmi_data {
	/* Serializes both WMI mailboxes and shared device lifetime. */
	struct mutex lock;
	struct wmi_device *fan_wdev;
	struct wmi_device *mbv_wdev;
	struct device *hwmon_dev;
	acpi_handle policy_handles[THINKBOOK_POLICY_COUNT];
};

static struct thinkbook_wmi_data thinkbook_wmi_data = {
	.lock = __MUTEX_INITIALIZER(thinkbook_wmi_data.lock),
};

static const char * const thinkbook_wmi_temp_labels[] = {
	"CPU DTS",
	"GPU DTS",
	"CPU thermistor",
	"GPU thermistor",
	"Charge thermistor",
	"Ambient",
	"USB 5V",
};

static const char * const thinkbook_policy_paths[THINKBOOK_POLICY_COUNT] = {
	"\\_SB.PC00.LPCB.EC0.FCMO",
	"\\SUBE",
	"\\CICF",
	"\\CICM",
	"\\VMMC",
	"\\SMMC",
	"\\FCAP",
};

static int thinkbook_init_policy_handles(struct thinkbook_wmi_data *data)
{
	acpi_object_type type;
	acpi_status status;
	int i;

	for (i = 0; i < ARRAY_SIZE(thinkbook_policy_paths); i++) {
		status = acpi_get_handle(NULL,
					 (acpi_string)thinkbook_policy_paths[i],
					 &data->policy_handles[i]);
		if (ACPI_FAILURE(status))
			return -ENODEV;

		status = acpi_get_type(data->policy_handles[i], &type);
		if (ACPI_FAILURE(status) || type != ACPI_TYPE_LOCAL_REGION_FIELD)
			return -ENODEV;
	}

	return 0;
}

static ssize_t thinkbook_policy_field_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct thinkbook_wmi_data *data = dev_get_drvdata(dev);
	struct sensor_device_attribute *sensor_attr = to_sensor_dev_attr(attr);
	unsigned long long value;
	acpi_status status;

	if (sensor_attr->index < 0 ||
	    sensor_attr->index >= THINKBOOK_POLICY_COUNT)
		return -EINVAL;

	mutex_lock(&data->lock);
	status = acpi_evaluate_integer(data->policy_handles[sensor_attr->index],
				       NULL, NULL, &value);
	mutex_unlock(&data->lock);
	if (ACPI_FAILURE(status))
		return -EIO;

	return sysfs_emit(buf, "%llu\n", value);
}

static SENSOR_DEVICE_ATTR_RO(firmware_profile_mode,
				     thinkbook_policy_field, THINKBOOK_POLICY_FCMO);
static SENSOR_DEVICE_ATTR_RO(bios_enhanced_performance,
				     thinkbook_policy_field, THINKBOOK_POLICY_SUBE);
static SENSOR_DEVICE_ATTR_RO(dytc_function, thinkbook_policy_field,
				     THINKBOOK_POLICY_CICF);
static SENSOR_DEVICE_ATTR_RO(dytc_mode, thinkbook_policy_field,
				     THINKBOOK_POLICY_CICM);
static SENSOR_DEVICE_ATTR_RO(dytc_mmc_enabled,
				     thinkbook_policy_field, THINKBOOK_POLICY_VMMC);
static SENSOR_DEVICE_ATTR_RO(dytc_mmc_mode, thinkbook_policy_field,
				     THINKBOOK_POLICY_SMMC);
static SENSOR_DEVICE_ATTR_RO(dytc_capabilities,
				     thinkbook_policy_field, THINKBOOK_POLICY_FCAP);

static struct attribute *thinkbook_wmi_extra_attrs[] = {
	&sensor_dev_attr_firmware_profile_mode.dev_attr.attr,
	&sensor_dev_attr_bios_enhanced_performance.dev_attr.attr,
	&sensor_dev_attr_dytc_function.dev_attr.attr,
	&sensor_dev_attr_dytc_mode.dev_attr.attr,
	&sensor_dev_attr_dytc_mmc_enabled.dev_attr.attr,
	&sensor_dev_attr_dytc_mmc_mode.dev_attr.attr,
	&sensor_dev_attr_dytc_capabilities.dev_attr.attr,
	NULL,
};

static const struct attribute_group thinkbook_wmi_extra_group = {
	.attrs = thinkbook_wmi_extra_attrs,
};

static const struct attribute_group *thinkbook_wmi_extra_groups[] = {
	&thinkbook_wmi_extra_group,
	NULL,
};

static int thinkbook_wmi_invoke_u32(struct wmi_device *wdev, u32 method_id,
				    const __le32 *input_data, u32 *result)
{
	const struct wmi_buffer input = {
		.length = input_data ? sizeof(*input_data) : 0,
		.data = (void *)input_data,
	};
	struct wmi_buffer output = { };
	int ret;

	ret = wmidev_invoke_method(wdev, 0, method_id, &input, &output,
				   sizeof(*result));
	if (ret)
		return ret;

	*result = le32_to_cpup(output.data);
	kfree(output.data);

	return 0;
}

static int thinkbook_wmi_read_fan(struct thinkbook_wmi_data *data, int channel,
				  long *value)
{
	u32 result;
	int ret;

	if (!data->fan_wdev)
		return -ENODEV;

	ret = thinkbook_wmi_invoke_u32(data->fan_wdev, channel == 0 ? 3 : 5,
				       NULL, &result);
	if (!ret)
		*value = result;

	return ret;
}

static int thinkbook_wmi_read_temp(struct thinkbook_wmi_data *data, int channel,
				   long *value)
{
	__le32 input_data = cpu_to_le32(((channel + 1) << 8) | 0x60);
	u32 result;
	int ret;

	if (!data->mbv_wdev)
		return -ENODEV;

	ret = thinkbook_wmi_invoke_u32(data->mbv_wdev, 5, &input_data, &result);
	if (ret)
		return ret;

	if (result > 0xff || result == 1 || result == 0xfa)
		return -EIO;

	if (!result)
		return -ENODATA;

	*value = result * 1000;
	return 0;
}

static umode_t thinkbook_wmi_is_visible(const void *drvdata,
					enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	if (type == hwmon_fan && attr == hwmon_fan_input && channel < 2)
		return 0444;

	if (type == hwmon_temp && channel < ARRAY_SIZE(thinkbook_wmi_temp_labels) &&
	    (attr == hwmon_temp_input || attr == hwmon_temp_label))
		return 0444;

	return 0;
}

static int thinkbook_wmi_read(struct device *dev,
			      enum hwmon_sensor_types type,
			      u32 attr, int channel, long *value)
{
	struct thinkbook_wmi_data *data = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&data->lock);

	if (type == hwmon_fan && attr == hwmon_fan_input && channel < 2)
		ret = thinkbook_wmi_read_fan(data, channel, value);
	else if (type == hwmon_temp && attr == hwmon_temp_input &&
		 channel < ARRAY_SIZE(thinkbook_wmi_temp_labels))
		ret = thinkbook_wmi_read_temp(data, channel, value);
	else
		ret = -EOPNOTSUPP;

	mutex_unlock(&data->lock);
	return ret;
}

static int thinkbook_wmi_read_string(struct device *dev,
				     enum hwmon_sensor_types type,
				     u32 attr, int channel,
				     const char **str)
{
	if (type != hwmon_temp || attr != hwmon_temp_label ||
	    channel >= ARRAY_SIZE(thinkbook_wmi_temp_labels))
		return -EOPNOTSUPP;

	*str = thinkbook_wmi_temp_labels[channel];
	return 0;
}

static const struct hwmon_ops thinkbook_wmi_hwmon_ops = {
	.is_visible = thinkbook_wmi_is_visible,
	.read = thinkbook_wmi_read,
	.read_string = thinkbook_wmi_read_string,
};

static const u32 thinkbook_wmi_fan_config[] = {
	HWMON_F_INPUT,
	HWMON_F_INPUT,
	0,
};

static const struct hwmon_channel_info thinkbook_wmi_fan_info = {
	.type = hwmon_fan,
	.config = thinkbook_wmi_fan_config,
};

static const u32 thinkbook_wmi_temp_config[] = {
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	HWMON_T_INPUT | HWMON_T_LABEL,
	0,
};

static const struct hwmon_channel_info thinkbook_wmi_temp_info = {
	.type = hwmon_temp,
	.config = thinkbook_wmi_temp_config,
};

static const struct hwmon_channel_info * const thinkbook_wmi_info[] = {
	&thinkbook_wmi_fan_info,
	&thinkbook_wmi_temp_info,
	NULL,
};

static const struct hwmon_chip_info thinkbook_wmi_chip_info = {
	.ops = &thinkbook_wmi_hwmon_ops,
	.info = thinkbook_wmi_info,
};

static int thinkbook_wmi_register_hwmon(struct thinkbook_wmi_data *data)
{
	int ret;

	if (data->hwmon_dev || !data->fan_wdev || !data->mbv_wdev)
		return 0;

	data->hwmon_dev =
		hwmon_device_register_with_info(&data->fan_wdev->dev,
						"thinkbook_wmi", data,
						&thinkbook_wmi_chip_info,
						thinkbook_wmi_extra_groups);
	if (IS_ERR(data->hwmon_dev)) {
		ret = PTR_ERR(data->hwmon_dev);
		data->hwmon_dev = NULL;
		return ret;
	}

	return 0;
}

static struct device *
thinkbook_wmi_detach_hwmon(struct thinkbook_wmi_data *data)
{
	struct device *hwmon_dev = data->hwmon_dev;

	data->hwmon_dev = NULL;
	return hwmon_dev;
}

static int thinkbook_fan_wmi_probe(struct wmi_device *wdev, const void *context)
{
	int ret;

	if (wmidev_instance_count(wdev) != 1)
		return -ENODEV;

	mutex_lock(&thinkbook_wmi_data.lock);
	thinkbook_wmi_data.fan_wdev = wdev;
	ret = thinkbook_wmi_register_hwmon(&thinkbook_wmi_data);
	if (ret)
		thinkbook_wmi_data.fan_wdev = NULL;
	mutex_unlock(&thinkbook_wmi_data.lock);

	return ret;
}

static void thinkbook_fan_wmi_remove(struct wmi_device *wdev)
{
	struct device *hwmon_dev;

	mutex_lock(&thinkbook_wmi_data.lock);
	thinkbook_wmi_data.fan_wdev = NULL;
	hwmon_dev = thinkbook_wmi_detach_hwmon(&thinkbook_wmi_data);
	mutex_unlock(&thinkbook_wmi_data.lock);

	if (hwmon_dev)
		hwmon_device_unregister(hwmon_dev);
}

static int thinkbook_mbv_wmi_probe(struct wmi_device *wdev, const void *context)
{
	int ret;

	if (wmidev_instance_count(wdev) != 1)
		return -ENODEV;

	mutex_lock(&thinkbook_wmi_data.lock);
	thinkbook_wmi_data.mbv_wdev = wdev;
	ret = thinkbook_wmi_register_hwmon(&thinkbook_wmi_data);
	if (ret)
		thinkbook_wmi_data.mbv_wdev = NULL;
	mutex_unlock(&thinkbook_wmi_data.lock);

	return ret;
}

static void thinkbook_mbv_wmi_remove(struct wmi_device *wdev)
{
	struct device *hwmon_dev;

	mutex_lock(&thinkbook_wmi_data.lock);
	thinkbook_wmi_data.mbv_wdev = NULL;
	hwmon_dev = thinkbook_wmi_detach_hwmon(&thinkbook_wmi_data);
	mutex_unlock(&thinkbook_wmi_data.lock);

	if (hwmon_dev)
		hwmon_device_unregister(hwmon_dev);
}

static const struct wmi_device_id thinkbook_fan_wmi_id_table[] = {
	{ THINKBOOK_FAN_WMI_GUID, NULL },
	{ }
};
MODULE_DEVICE_TABLE(wmi, thinkbook_fan_wmi_id_table);

static const struct wmi_device_id thinkbook_mbv_wmi_id_table[] = {
	{ THINKBOOK_MBV_WMI_GUID, NULL },
	{ }
};
MODULE_DEVICE_TABLE(wmi, thinkbook_mbv_wmi_id_table);

static struct wmi_driver thinkbook_fan_wmi_driver = {
	.driver = {
		.name = "thinkbook-wmi-fan",
	},
	.id_table = thinkbook_fan_wmi_id_table,
	.probe = thinkbook_fan_wmi_probe,
	.remove = thinkbook_fan_wmi_remove,
};

static struct wmi_driver thinkbook_mbv_wmi_driver = {
	.driver = {
		.name = "thinkbook-wmi-mbv",
	},
	.id_table = thinkbook_mbv_wmi_id_table,
	.probe = thinkbook_mbv_wmi_probe,
	.remove = thinkbook_mbv_wmi_remove,
};

static const struct dmi_system_id thinkbook_wmi_dmi_table[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "21J8"),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "LNVNB161216"),
			DMI_EXACT_MATCH(DMI_BIOS_VERSION, "LRCN52WW"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, thinkbook_wmi_dmi_table);

static int __init thinkbook_wmi_init(void)
{
	int ret;

	if (!dmi_check_system(thinkbook_wmi_dmi_table))
		return -ENODEV;

	ret = thinkbook_init_policy_handles(&thinkbook_wmi_data);
	if (ret)
		return ret;

	ret = wmi_driver_register(&thinkbook_mbv_wmi_driver);
	if (ret)
		return ret;

	ret = wmi_driver_register(&thinkbook_fan_wmi_driver);
	if (ret)
		wmi_driver_unregister(&thinkbook_mbv_wmi_driver);

	return ret;
}
module_init(thinkbook_wmi_init);

static void __exit thinkbook_wmi_exit(void)
{
	wmi_driver_unregister(&thinkbook_fan_wmi_driver);
	wmi_driver_unregister(&thinkbook_mbv_wmi_driver);
}
module_exit(thinkbook_wmi_exit);

MODULE_AUTHOR("OpenCode reverse-engineering probe");
MODULE_DESCRIPTION("Read-only Lenovo ThinkBook fan and temperature WMI hwmon driver");
MODULE_LICENSE("GPL");
