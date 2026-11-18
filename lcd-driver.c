#include <linux/module.h>
#include <linux/init.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/kref.h>
#include <linux/workqueue.h>

/* PCF8574 pin mapping */
#define LCD_RS				0x01
#define LCD_RW				0x02
#define LCD_EN				0x04
#define LCD_BL				0x08

/* HD44780 commands */
#define LCD_CLEAR			0x01
#define LCD_HOME			0x02
#define LCD_ENTRY_MODE		0x06
#define LCD_DISPLAY_OFF		0x08
#define LCD_DISPLAY_ON		0x0C
#define LCD_FUNC_4BIT_2L	0x28
#define LCD_SET_DDRAM		0x80

#define LCD_MAX_TEXT		1024
#define LCD_WIDTH			16

#define LCD_ACT_PREFIX		"action:"
#define LCD_ACT_CLEAR		"action: clear"
#define LCD_ACT_DISPLAY		"action: display "

static unsigned int scroll_ms = 300;
module_param(scroll_ms, uint, 0644);
MODULE_PARM_DESC(scroll_ms, "Scroll step in milliseconds");

struct lcd_data {
	struct i2c_client *client;
	u8 backlight;
	struct miscdevice mdev;
	struct mutex lock;
	char *text;
	size_t len;
	int pos;
	struct delayed_work work;
	struct kref ref;
	bool removed;
};

static int write_raw(struct lcd_data *data, u8 val)
{
	return i2c_smbus_write_byte(data->client, val | data->backlight);
}

static int write_nibble(struct lcd_data *data, u8 nibble, u8 rs)
{
	u8 raw = (nibble << 4) | rs | LCD_EN;
	int ret;

	ret = write_raw(data, raw);
	if (ret)
		return ret;

	raw = (nibble << 4) | rs;
	return write_raw(data, raw);
}

static int write_byte(struct lcd_data *data, u8 byte, u8 rs)
{
	int ret;

	ret = write_nibble(data, byte >> 4, rs);
	if (ret)
		return ret;

	return write_nibble(data, byte & 0x0F, rs);
}

static int lcd_cmd(struct lcd_data *data, u8 cmd)
{
	int ret = write_byte(data, cmd, 0x00);

	if (cmd == LCD_CLEAR || cmd == LCD_HOME)
		usleep_range(2000, 3000);

	return ret;
}

static int lcd_char(struct lcd_data *data, char c)
{
	return write_byte(data, c, LCD_RS);
}

static void lcd_free(struct kref *ref)
{
	struct lcd_data *lcd = container_of(ref, struct lcd_data, ref);

	kfree(lcd->text);
	kfree(lcd);
}

static int lcd_init(struct lcd_data *data)
{
	int ret;

	msleep(50);

	ret = write_nibble(data, 0x3, 0);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = write_nibble(data, 0x3, 0);
	if (ret)
		return ret;
	usleep_range(150, 300);

	ret = write_nibble(data, 0x3, 0);
	if (ret)
		return ret;
	usleep_range(150, 300);

	ret = write_nibble(data, 0x2, 0);
	if (ret)
		return ret;
	usleep_range(150, 300);

	ret = lcd_cmd(data, LCD_FUNC_4BIT_2L);
	if (ret)
		return ret;

	ret = lcd_cmd(data, LCD_DISPLAY_OFF);
	if (ret)
		return ret;

	ret = lcd_cmd(data, LCD_CLEAR);
	if (ret)
		return ret;

	ret = lcd_cmd(data, LCD_ENTRY_MODE);
	if (ret)
		return ret;

	return lcd_cmd(data, LCD_DISPLAY_ON);
}

static int lcd_clear(struct lcd_data *data)
{
	return lcd_cmd(data, LCD_CLEAR);
}

static void lcd_scroll(struct work_struct *w)
{
	struct lcd_data *lcd = container_of(to_delayed_work(w), struct lcd_data, work);
	int ret;

	mutex_lock(&lcd->lock);
	if (lcd->removed) {
		mutex_unlock(&lcd->lock);
		return;
	}

	if (lcd->len == 0) {
		ret = lcd_clear(lcd);
		goto out;
	}

	ret = lcd_cmd(lcd, LCD_SET_DDRAM);
	if (ret)
		goto out;

	for (int i = 0; i < LCD_WIDTH; i++) {
		int t = i - lcd->pos;
		char c = (t >= 0 && t < (int)lcd->len) ? lcd->text[t] : ' ';

		ret = lcd_char(lcd, c);
		if (ret)
			goto out;
	}

	if (--lcd->pos < -(int)lcd->len)
		lcd->pos = LCD_WIDTH;

	schedule_delayed_work(&lcd->work, msecs_to_jiffies(max(scroll_ms, 100U)));
out:
	if (ret)
		dev_err_ratelimited(&lcd->client->dev, "LCD write failed: %d\n", ret);
	mutex_unlock(&lcd->lock);
}

static ssize_t lcd_write(struct file *file, const char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	struct lcd_data *lcd = container_of(file->private_data,
					    struct lcd_data, mdev);
	char *buf;
	char *old_buf;
	size_t len = count;

	if (count == 0)
		return 0;

	if (count > LCD_MAX_TEXT)
		return -EINVAL;

	buf = memdup_user_nul(ubuf, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (len && buf[len - 1] == '\n')
		buf[--len] = '\0';

	if (!strcmp(buf, LCD_ACT_CLEAR)) {
		kfree(buf);
		buf = NULL;
		len = 0;
	} else if (str_has_prefix(buf, LCD_ACT_DISPLAY)) {
		size_t n = strlen(LCD_ACT_DISPLAY);

		if (len == n) {
			kfree(buf);
			return -EINVAL;
		}
		memmove(buf, buf + n, len - n + 1);
		len -= n;
	} else if (str_has_prefix(buf, LCD_ACT_PREFIX)) {
		kfree(buf);
		return -EINVAL;
	}

	for (size_t i = 0; i < len; ++i) {
		u8 c = buf[i];

		if (c < 0x20 || c > 0x7E)
			buf[i] = ' ';
	}

	mutex_lock(&lcd->lock);
	if (lcd->removed) {
		mutex_unlock(&lcd->lock);
		kfree(buf);
		return -ENODEV;
	}

	old_buf = lcd->text;
	lcd->text = buf;
	lcd->len = len;
	lcd->pos = LCD_WIDTH;
	mod_delayed_work(system_wq, &lcd->work, 0);
	mutex_unlock(&lcd->lock);
	kfree(old_buf);

	return count;
}

static int lcd_open(struct inode *inode, struct file *file)
{
	struct lcd_data *lcd = container_of(file->private_data,
					    struct lcd_data, mdev);

	kref_get(&lcd->ref);

	return stream_open(inode, file);
}

static int lcd_release(struct inode *inode, struct file *file)
{
	struct lcd_data *lcd = container_of(file->private_data,
					    struct lcd_data, mdev);

	kref_put(&lcd->ref, lcd_free);

	return 0;
}

static const struct file_operations lcd_fops = {
	.owner   = THIS_MODULE,
	.open    = lcd_open,
	.release = lcd_release,
	.write   = lcd_write,
};

static int lcd_probe(struct i2c_client *client)
{
	struct lcd_data *lcd;
	int ret;

	lcd = kzalloc(sizeof(*lcd), GFP_KERNEL);
	if (!lcd)
		return -ENOMEM;

	mutex_init(&lcd->lock);
	INIT_DELAYED_WORK(&lcd->work, lcd_scroll);

	lcd->mdev.minor = MISC_DYNAMIC_MINOR;
	lcd->backlight = LCD_BL;
	lcd->client = client;
	lcd->mdev.name = "lcd";
	lcd->mdev.fops = &lcd_fops;

	ret = lcd_init(lcd);
	if (ret) {
		kfree(lcd);
		return dev_err_probe(&client->dev, ret, "LCD init failed\n");
	}

	i2c_set_clientdata(client, lcd);
	kref_init(&lcd->ref);

	ret = misc_register(&lcd->mdev);
	if (ret) {
		kfree(lcd);
		return ret;
	}

	dev_info(&client->dev, "probed\n");
	return 0;
}

static void lcd_remove(struct i2c_client *client)
{
	struct lcd_data *lcd = i2c_get_clientdata(client);

	misc_deregister(&lcd->mdev);

	mutex_lock(&lcd->lock);
	lcd->removed = true;
	mutex_unlock(&lcd->lock);

	cancel_delayed_work_sync(&lcd->work);

	/* Work is stopped and can't be re-queued, so no lock needed */
	lcd_clear(lcd);
	kref_put(&lcd->ref, lcd_free);

	dev_info(&client->dev, "removed\n");
}

static const struct i2c_device_id lcd_id[] = {
	{ "petrov", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, lcd_id);

static struct i2c_driver lcd_driver = {
	.probe    = lcd_probe,
	.remove   = lcd_remove,
	.id_table = lcd_id,
	.driver   = {
		.name = "lcd",
	},
};

module_i2c_driver(lcd_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Denys Petrov");
MODULE_DESCRIPTION("LCD I2C driver");
