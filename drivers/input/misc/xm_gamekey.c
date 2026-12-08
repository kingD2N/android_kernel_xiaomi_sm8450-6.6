// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/gpio.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/regulator/consumer.h>
#include <linux/input.h>
#include <linux/workqueue.h>
#include <linux/pinctrl/consumer.h>

struct gk_button;

struct xm_gamekey {
	struct device *dev;
	struct regulator *vdd;
	struct input_dev *input;
	struct pinctrl *pct;
	struct pinctrl_state *st_active, *st_suspend;
	unsigned int debounce_ms;

	struct gk_button *btn[4];
};

enum gk_id { GK_KEY_L, GK_KEY_R, GK_HALL_L, GK_HALL_R };

struct gk_button {
	const char *name;
	enum gk_id id;
	struct gpio_desc *gpiod;
	int irq;
	struct delayed_work dwork;
	struct xm_gamekey *parent;
	bool active_low;
	int state;	/* last reported value after active_low inversion */
};

static void gk_report(struct gk_button *b)
{
	int val = gpiod_get_value_cansleep(b->gpiod);
	if (val < 0)
		return;

	if (b->active_low)
		val = !val;

	b->state = val;

	dev_dbg(b->parent->dev, "[%d] %s = %d | %d\n", b->id, b->name, val, b->active_low);

	if (b->id > GK_KEY_R) {
		int code;

		switch (b->id) {
			case GK_HALL_L:
				code = val ? KEY_F4 : KEY_F3;
				break;
			case GK_HALL_R:
				code = val ? KEY_F6 : KEY_F5;
				break;
			default:
				code = 0;
				break;
		}

		input_report_key(b->parent->input, code, 1);
		input_sync(b->parent->input);

		input_report_key(b->parent->input, code, 0);
		input_sync(b->parent->input);
	} else {
		int code;

		switch (b->id) {
			case GK_KEY_L:
				code = KEY_F1;
				break;
			case GK_KEY_R:
				code = KEY_F2;
				break;
			default:
				code = 0;
				break;
		}
		
		input_report_key(b->parent->input, code, !val);
		input_sync(b->parent->input);
	}

}

static void gk_work(struct work_struct *ws)
{
	struct delayed_work *dw = to_delayed_work(ws);
	struct gk_button *b = container_of(dw, struct gk_button, dwork);
	gk_report(b);
}

/*
 * Dilepas oleh devres. Didaftarkan sebelum IRQ tombolnya, jadi baru jalan
 * setelah IRQ itu dibebaskan: work tidak bisa dijadwalkan ulang lagi.
 */
static void gk_cancel_work(void *data)
{
	struct gk_button *b = data;

	cancel_delayed_work_sync(&b->dwork);
}

/* Dilepas oleh devres, setelah semua IRQ dibebaskan dan work dibatalkan. */
static void gk_disable_vreg(void *data)
{
	regulator_disable(data);
}

static irqreturn_t gk_irq(int irq, void *data)
{
	struct gk_button *b = data;
	mod_delayed_work(system_wq, &b->dwork, msecs_to_jiffies(b->parent->debounce_ms));
	return IRQ_HANDLED;
}

static struct gpio_desc *gk_get_gpiod(struct device *dev,
				      const char *newname, const char *oldname,
				      enum gpiod_flags flags)
{
	struct gpio_desc *d;

	d = devm_gpiod_get_optional(dev, newname, flags);
	if (!IS_ERR_OR_NULL(d))
		return d;

	if (IS_ERR(d) && PTR_ERR(d) != -ENOENT)
		return d;

	/*
	 * The ingres DT uses bare "key_left = <&tlmm ...>" properties without
	 * the -gpios suffix; devm_gpiod_get_from_of_node() is gone in 6.6.
	 */
	{
		int gpio, ret;

		gpio = of_get_named_gpio(dev->of_node, oldname, 0);
		if (gpio < 0)
			return ERR_PTR(gpio);
		ret = devm_gpio_request_one(dev, gpio,
				(flags & GPIOD_FLAGS_BIT_DIR_OUT) ? GPIOF_OUT_INIT_LOW : GPIOF_IN,
				newname);
		if (ret)
			return ERR_PTR(ret);
		return gpio_to_desc(gpio);
	}
}

/*
 * hall_left / hall_right: 1 while the trigger is popped up (reported as
 * KEY_F3 / KEY_F5), 0 while it is retracted (KEY_F4 / KEY_F6). The input
 * events only carry changes, so userspace reads these for the initial state.
 */
static ssize_t gk_hall_show(struct gk_button *b, char *buf)
{
	if (!b)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", b->state ? 0 : 1);
}

static ssize_t hall_left_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xm_gamekey *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return gk_hall_show(ctx->btn[GK_HALL_L], buf);
}
static DEVICE_ATTR_RO(hall_left);

static ssize_t hall_right_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct xm_gamekey *ctx = dev_get_drvdata(dev);

	if (!ctx)
		return -ENODEV;
	return gk_hall_show(ctx->btn[GK_HALL_R], buf);
}
static DEVICE_ATTR_RO(hall_right);

static struct attribute *gk_attrs[] = {
	&dev_attr_hall_left.attr,
	&dev_attr_hall_right.attr,
	NULL,
};
ATTRIBUTE_GROUPS(gk);

static int xm_gamekey_probe(struct platform_device *pdev)
{
	int ret, i;
	struct xm_gamekey *ctx;
	static const struct { const char *newp; const char *oldp; enum gk_id id; } map[] = {
		{ "key-left",  "key_left",  GK_KEY_L  },
		{ "key-right", "key_right", GK_KEY_R  },
		{ "hall-left", "hall_left", GK_HALL_L },
		{ "hall-right","hall_right",GK_HALL_R },
	};

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx) return -ENOMEM;
	ctx->dev = &pdev->dev;

	of_property_read_u32(pdev->dev.of_node, "debounce_time", &ctx->debounce_ms);
	if (!ctx->debounce_ms) ctx->debounce_ms = 5;

	ctx->pct = devm_pinctrl_get(&pdev->dev);
	if (!IS_ERR(ctx->pct)) {
		ctx->st_active  = pinctrl_lookup_state(ctx->pct, "gamekey_active");
		ctx->st_suspend = pinctrl_lookup_state(ctx->pct, "gamekey_suspend");
		if (!IS_ERR(ctx->st_active))
			pinctrl_select_state(ctx->pct, ctx->st_active);
	}

	ctx->vdd = devm_regulator_get(&pdev->dev, "gamekey_vreg");
	if (IS_ERR(ctx->vdd)) {
		dev_err(&pdev->dev, "regulator gamekey_vreg not found: %ld\n", PTR_ERR(ctx->vdd));
		return PTR_ERR(ctx->vdd);
	}
	ret = regulator_enable(ctx->vdd);
	if (ret) return ret;
	ret = devm_add_action_or_reset(&pdev->dev, gk_disable_vreg, ctx->vdd);
	if (ret) return ret;

	ctx->input = devm_input_allocate_device(&pdev->dev);
	if (!ctx->input) return -ENOMEM;
	ctx->input->name = "xm_gamekey";
	ctx->input->phys = "xm_gamekey/input0";
	ctx->input->id.bustype = BUS_HOST;

	for (i = 0; i < 4; i++) {
		struct gk_button *b = devm_kzalloc(&pdev->dev, sizeof(*b), GFP_KERNEL);
		if (!b) return -ENOMEM;
		ctx->btn[i] = b;
		b->parent = ctx;
		b->id = map[i].id;
		b->name = map[i].newp;
		b->gpiod = gk_get_gpiod(&pdev->dev, map[i].newp, map[i].oldp, GPIOD_IN);
		if (IS_ERR_OR_NULL(b->gpiod)) return b->gpiod ? PTR_ERR(b->gpiod) : -ENODEV;
		b->active_low = gpiod_is_active_low(b->gpiod);

		switch (map[i].id){
			case GK_KEY_L: {
				input_set_capability(ctx->input, EV_KEY, KEY_F1);
				break;
			}
			case GK_KEY_R: {
				input_set_capability(ctx->input, EV_KEY, KEY_F2);
				break;
			}
			case GK_HALL_L: {
				input_set_capability(ctx->input, EV_KEY, KEY_F4);
				input_set_capability(ctx->input, EV_KEY, KEY_F3);
				break;
			}
			case GK_HALL_R: {
				input_set_capability(ctx->input, EV_KEY, KEY_F5);
				input_set_capability(ctx->input, EV_KEY, KEY_F6);
				break;
			}
		}

		INIT_DELAYED_WORK(&b->dwork, gk_work);
		/* sebelum IRQ: saat dilepas, IRQ dibebaskan dulu baru work dibatalkan */
		ret = devm_add_action_or_reset(&pdev->dev, gk_cancel_work, b);
		if (ret) return ret;

		b->irq = gpiod_to_irq(b->gpiod);
		if (b->irq < 0) return b->irq;

		ret = devm_request_threaded_irq(&pdev->dev, b->irq, NULL, gk_irq,
				IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
				b->name, b);
		if (ret) return ret;

		gk_report(b);
	}

	ret = input_register_device(ctx->input);
	if (ret) return ret;

	platform_set_drvdata(pdev, ctx);
	dev_info(&pdev->dev, "xm_gamekey probed, debounce=%u ms\n", ctx->debounce_ms);
	return 0;
}

static int xm_gamekey_remove(struct platform_device *pdev)
{
	struct xm_gamekey *ctx = platform_get_drvdata(pdev);

	/*
	 * IRQ, work dan regulator dilepas devres sesudah fungsi ini, dengan
	 * urutan: IRQ tiap tombol -> work tombol itu -> regulator.
	 */
	if (!IS_ERR(ctx->pct) && !IS_ERR_OR_NULL(ctx->st_suspend))
		pinctrl_select_state(ctx->pct, ctx->st_suspend);

	return 0;
}

static const struct of_device_id xm_gamekey_of_match[] = {
	{ .compatible = "xm,gamekey" },
	{ }
};
MODULE_DEVICE_TABLE(of, xm_gamekey_of_match);

static struct platform_driver xm_gamekey_driver = {
	.driver = {
		.name = "xm_gamekey",
		.of_match_table = xm_gamekey_of_match,
		.dev_groups = gk_groups,
	},
	.probe  = xm_gamekey_probe,
	.remove = xm_gamekey_remove,
};
module_platform_driver(xm_gamekey_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Xiaomi gamekey buttons support");
MODULE_AUTHOR("n08i40k");

