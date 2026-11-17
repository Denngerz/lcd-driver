// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/init.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>

/* PCF8574 pin mapping */
#define LCD_RS			0x01
#define LCD_RW			0x02
#define LCD_EN			0x04
#define LCD_BL			0x08

/* HD44780 commands */
#define LCD_CLEAR		0x01
#define LCD_HOME		0x02
#define LCD_ENTRY_MODE		0x06
#define LCD_DISPLAY_OFF		0x08
#define LCD_DISPLAY_ON		0x0C
#define LCD_FUNC_4BIT_2L	0x28

struct lcd_data {
	struct i2c_client *client;
	u8 backlight;
	struct miscdevice mdev;
	struct mutex lock;
    char *text; 
    size_t len;
    size_t pos;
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

static ssize_t lcd_write(struct file *file, const char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	return count;
}

static int lcd_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int lcd_release(struct inode *inode, struct file *file)
{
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

	lcd = kzalloc(&client->dev, sizeof(*lcd), GFP_KERNEL);
	if (!lcd)
		return -ENOMEM;

	mutex_init(&lcd->lock);

	lcd->mdev.minor = MISC_DYNAMIC_MINOR;
	lcd->backlight = LCD_BL;
	lcd->client = client;
	lcd->mdev.name = "lcd";
	lcd->mdev.fops = &lcd_fops;
	ret = lcd_init(lcd);
    if (ret)
        return dev_err_probe(&client->dev, ret, "LCD init failed\n");

	i2c_set_clientdata(client, lcd);

	ret = misc_register(&lcd->mdev);
	if (ret)
		return ret;

	dev_info(&client->dev, "probed\n");
	return 0;
}

static void lcd_remove(struct i2c_client *client)
{
	struct lcd_data *lcd = i2c_get_clientdata(client);

	misc_deregister(&lcd->mdev);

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
