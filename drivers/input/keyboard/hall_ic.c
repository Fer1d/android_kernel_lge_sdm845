#include <linux/module.h>
#include <linux/types.h>
#include <linux/init.h>
#include <linux/device.h>
#include <linux/hall_ic.h>
#include <linux/err.h>

struct class *hallic_class;

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
		char *buf)
{
	struct hallic_dev *hdev = (struct hallic_dev *)
		dev_get_drvdata(dev);

	return sprintf(buf, "%d\n", READ_ONCE(hdev->state));
}

static DEVICE_ATTR(state, S_IRUGO, state_show, NULL);

void hallic_set_state(struct hallic_dev *hdev, int state)
{
	char name_buf[40];
	char state_buf[40];
	char *uevent_message[] = { name_buf, state_buf, NULL };

	if (hdev->state == state)
		return;

	WRITE_ONCE(hdev->state, state);
	snprintf(name_buf, sizeof(name_buf), "SWITCH_NAME=%s", hdev->name);
	snprintf(state_buf, sizeof(state_buf), "SWITCH_STATE=%d", state);
	kobject_uevent_env(&hdev->dev->kobj, KOBJ_CHANGE, uevent_message);
}

static int create_hallic_class(void)
{
	if (!hallic_class) {
		hallic_class = class_create(THIS_MODULE, "smartcover");
		if (IS_ERR(hallic_class))
			return PTR_ERR(hallic_class);
	}

	return 0;
}

int hallic_register(struct hallic_dev *hdev)
{
	struct device *dev;
	int ret;

	if (!hdev || !hdev->name)
		return -EINVAL;
	if (IS_ERR_OR_NULL(hallic_class))
		return -ENODEV;

	hdev->state = 0;
	dev = device_create(hallic_class, NULL, MKDEV(0, 1), hdev, "%s",
			    hdev->name);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

	ret = device_create_file(dev, &dev_attr_state);
	if (ret) {
		device_unregister(dev);
		return ret;
	}
	hdev->dev = dev;
	return 0;
}

void hallic_unregister(struct hallic_dev *hdev)
{
	/* Both covers use the same dev_t; unregister the exact instance. */
	device_remove_file(hdev->dev, &dev_attr_state);
	device_unregister(hdev->dev);
	hdev->dev = NULL;
}

static int __init hallic_class_init(void)
{
	return create_hallic_class();
}

static void __exit hallic_class_exit(void)
{
	class_destroy(hallic_class);
}

module_init(hallic_class_init);
module_exit(hallic_class_exit);

MODULE_AUTHOR("Choonmin Lee <choonmin.lee@lge.com>");
MODULE_DESCRIPTION("Hall IC class driver");
MODULE_LICENSE("GPL");

