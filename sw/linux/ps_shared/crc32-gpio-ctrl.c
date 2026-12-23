#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/slab.h>

#define DEV_NAME            "crc32_gpio"
#define BTN_COMPATIBLE      "crc32,btns-gpio"
#define LED_COMPATIBLE      "crc32,status-led"

#define NUM_BTNS            3
#define BTN_MASK_3BIT       0x07U

/* Standard Xilinx AXI GPIO register offsets */
#define XGPIO_DATA_OFF      0x0000U
#define XGPIO_TRI_OFF       0x0004U
#define XGPIO_GIER_OFF      0x011CU
#define XGPIO_IPISR_OFF     0x0120U
#define XGPIO_IPIER_OFF     0x0128U

#define XGPIO_GIER_ENABLE   0x80000000U
#define XGPIO_CH1_IRQ_MASK  0x00000001U

/* LED modes for user-space FSM */
enum led_mode {
    LED_MODE_OFF   = 0, /* UNTRUSTED / INIT) */
    LED_MODE_ON    = 1, /* SAFE */
    LED_MODE_BLINK = 2, /* ALARM */
};

struct crc32_gpio_dev {
    dev_t dev_num;
    struct cdev cdev;
    struct class *cls;
    struct device *dev;

    void __iomem *btn_base;
    void __iomem *led_base;
    int btn_irq;
    int irq_requested;

    struct timer_list blink_timer;
    spinlock_t lock;
    wait_queue_head_t wq;

    int led_mode;
    int blink_state;
    int last_btn;      /* 1..3 for Button 1..3, 0 if none */
    u32 event_count;
    int event_ready;
};

static struct crc32_gpio_dev *g_c32_dev;

static void write_led_pin(struct crc32_gpio_dev *d, int on)
{
    if (d->led_base)
        iowrite32(on ? 0x01U : 0x00U, d->led_base + XGPIO_DATA_OFF);
}

static void blink_timer_fn(struct timer_list *t)
{
    struct crc32_gpio_dev *d = from_timer(d, t, blink_timer);
    unsigned long flags;
    int mode, state;

    spin_lock_irqsave(&d->lock, flags);
    mode = d->led_mode;
    if (mode == LED_MODE_BLINK) {
        d->blink_state = !d->blink_state;
        state = d->blink_state;
    } else {
        state = (mode == LED_MODE_ON) ? 1 : 0;
    }
    spin_unlock_irqrestore(&d->lock, flags);

    write_led_pin(d, state);

    if (mode == LED_MODE_BLINK)
        mod_timer(&d->blink_timer, jiffies + (HZ / 4)); /* ~2Hz 閃爍 */
}

static void apply_led_mode_locked(struct crc32_gpio_dev *d, int new_mode)
{
    d->led_mode = new_mode;

    if (new_mode == LED_MODE_ON) {
        del_timer(&d->blink_timer);
        d->blink_state = 1;
        write_led_pin(d, 1);
    } else if (new_mode == LED_MODE_OFF) {
        del_timer(&d->blink_timer);
        d->blink_state = 0;
        write_led_pin(d, 0);
    } else { /* LED_MODE_BLINK */
        d->blink_state = 1;
        write_led_pin(d, 1);
        mod_timer(&d->blink_timer, jiffies + (HZ / 4));
    }
}

#define BTN_ACTIVE_LOW 0

static int decode_button_press(u32 raw_val)
{
    u32 active = raw_val & BTN_MASK_3BIT;
    int i;

#if BTN_ACTIVE_LOW
    active = (~active) & BTN_MASK_3BIT;
#endif
    if (!active)
        return 0;

    for (i = 0; i < NUM_BTNS; i++) {
        if (active & (1U << i))
            return i + 1; /* return btn number 1, 2, 3 */
    }
    return 0;
}

static irqreturn_t c32_btn_irq_handler(int irq, void *dev_id)
{
    struct crc32_gpio_dev *d = dev_id;
    u32 isr, btn_raw;
    int btn_num;
    unsigned long flags;

    if (!d || !d->btn_base)
        return IRQ_NONE;

    isr = ioread32(d->btn_base + XGPIO_IPISR_OFF);
    if (!(isr & XGPIO_CH1_IRQ_MASK))
        return IRQ_NONE;

    btn_raw = ioread32(d->btn_base + XGPIO_DATA_OFF);

    /* 寫 1 清除 AXI GPIO IP 中斷狀態旗標 */
    iowrite32(isr & XGPIO_CH1_IRQ_MASK, d->btn_base + XGPIO_IPISR_OFF);

    btn_num = decode_button_press(btn_raw);
    if (btn_num >= 1 && btn_num <= NUM_BTNS) {
        spin_lock_irqsave(&d->lock, flags);
        d->last_btn = btn_num;
        d->event_count++;
        d->event_ready = 1;
        spin_unlock_irqrestore(&d->lock, flags);

        wake_up_interruptible(&d->wq);
    }

    return IRQ_HANDLED;
}

static int c32_gpio_open(struct inode *inode, struct file *file)
{
    file->private_data = g_c32_dev;
    return 0;
}

/* 讀取按鍵事件，例如輸出: "btn=1 count=3\n" */
static ssize_t c32_gpio_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
    struct crc32_gpio_dev *d = file->private_data;
    char msg[64];
    int len, ret;
    unsigned long flags;
    int btn;
    u32 cnt;

    if (!d)
        return -ENODEV;

    if (!(file->f_flags & O_NONBLOCK)) {
        ret = wait_event_interruptible(d->wq, d->event_ready != 0);
        if (ret)
            return ret;
    } else if (!d->event_ready) {
        return -EAGAIN;
    }

    spin_lock_irqsave(&d->lock, flags);
    btn = d->last_btn;
    cnt = d->event_count;
    d->event_ready = 0;
    spin_unlock_irqrestore(&d->lock, flags);

    len = scnprintf(msg, sizeof(msg), "btn=%d count=%u\n", btn, cnt);
    if (count < (size_t)len)
        return -EINVAL;
    if (copy_to_user(buf, msg, len))
        return -EFAULT;

    return len;
}

/* 寫入 LED 模式: "0" (熄滅), "1" (恆亮), "2" (閃爍) */
static ssize_t c32_gpio_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
    struct crc32_gpio_dev *d = file->private_data;
    char kbuf[16];
    long mode_val;
    unsigned long flags;

    if (!d || count == 0)
        return -EINVAL;
    if (count >= sizeof(kbuf))
        count = sizeof(kbuf) - 1;

    if (copy_from_user(kbuf, buf, count))
        return -EFAULT;
    kbuf[count] = '\0';

    if (kstrtol(kbuf, 10, &mode_val) != 0)
        return -EINVAL;
    if (mode_val < LED_MODE_OFF || mode_val > LED_MODE_BLINK)
        return -EINVAL;

    spin_lock_irqsave(&d->lock, flags);
    apply_led_mode_locked(d, (int)mode_val);
    spin_unlock_irqrestore(&d->lock, flags);

    return (ssize_t)count;
}

static const struct file_operations c32_gpio_fops = {
    .owner = THIS_MODULE,
    .open  = c32_gpio_open,
    .read  = c32_gpio_read,
    .write = c32_gpio_write,
};

static int __init c32_gpio_init(void)
{
    struct crc32_gpio_dev *d;
    struct device_node *btn_np = NULL, *led_np = NULL;
    int ret;

    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d)
        return -ENOMEM;

    spin_lock_init(&d->lock);
    init_waitqueue_head(&d->wq);
    timer_setup(&d->blink_timer, blink_timer_fn, 0);
    d->led_mode = LED_MODE_OFF;
    g_c32_dev = d;

    btn_np = of_find_compatible_node(NULL, NULL, BTN_COMPATIBLE);
    if (!btn_np) {
        pr_err("%s: DT node '%s' not found\n", DEV_NAME, BTN_COMPATIBLE);
        ret = -ENODEV;
        goto err_free;
    }

    led_np = of_find_compatible_node(NULL, NULL, LED_COMPATIBLE);
    if (!led_np) {
        pr_err("%s: DT node '%s' not found\n", DEV_NAME, LED_COMPATIBLE);
        ret = -ENODEV;
        goto err_put_btn_np;
    }

    d->btn_base = of_iomap(btn_np, 0);
    d->led_base = of_iomap(led_np, 0);
    if (!d->btn_base || !d->led_base) {
        pr_err("%s: of_iomap failed\n", DEV_NAME);
        ret = -ENOMEM;
        goto err_iounmap;
    }

    d->btn_irq = irq_of_parse_and_map(btn_np, 0);
    if (d->btn_irq <= 0) {
        pr_err("%s: irq_of_parse_and_map failed (%d)\n", DEV_NAME, d->btn_irq);
        ret = -ENODEV;
        goto err_iounmap;
    }

    ret = alloc_chrdev_region(&d->dev_num, 0, 1, DEV_NAME);
    if (ret < 0)
        goto err_iounmap;

    cdev_init(&d->cdev, &c32_gpio_fops);
    d->cdev.owner = THIS_MODULE;
    ret = cdev_add(&d->cdev, d->dev_num, 1);
    if (ret < 0)
        goto err_unreg_chrdev;

    d->cls = class_create(THIS_MODULE, DEV_NAME);
    if (IS_ERR(d->cls)) {
        ret = PTR_ERR(d->cls);
        goto err_cdev_del;
    }

    d->dev = device_create(d->cls, NULL, d->dev_num, NULL, DEV_NAME);
    if (IS_ERR(d->dev)) {
        ret = PTR_ERR(d->dev);
        goto err_class_del;
    }

    /* 按鈕 GPIO 設為輸入，LED GPIO 設為輸出並初始熄滅 */
    iowrite32(BTN_MASK_3BIT, d->btn_base + XGPIO_TRI_OFF);
    iowrite32(0x00U, d->led_base + XGPIO_TRI_OFF);
    iowrite32(0x00U, d->led_base + XGPIO_DATA_OFF);

    /* 先關閉中斷並清除殘留 IPISR 旗標 */
    iowrite32(0x00U, d->btn_base + XGPIO_IPIER_OFF);
    iowrite32(0x00U, d->btn_base + XGPIO_GIER_OFF);
    iowrite32(XGPIO_CH1_IRQ_MASK, d->btn_base + XGPIO_IPISR_OFF);

    ret = request_irq(d->btn_irq, c32_btn_irq_handler, 0, DEV_NAME, d);
    if (ret) {
        pr_err("%s: request_irq(%d) failed (%d)\n", DEV_NAME, d->btn_irq, ret);
        goto err_device_del;
    }
    d->irq_requested = 1;

    /* 啟用 AXI GPIO Channel 1 中斷與全域中斷致能 */
    iowrite32(XGPIO_CH1_IRQ_MASK, d->btn_base + XGPIO_IPIER_OFF);
    iowrite32(XGPIO_GIER_ENABLE, d->btn_base + XGPIO_GIER_OFF);

    of_node_put(led_np);
    of_node_put(btn_np);

    pr_info("%s: loaded (/dev/%s), btn_irq=%d\n", DEV_NAME, DEV_NAME, d->btn_irq);
    return 0;

err_device_del:
    device_destroy(d->cls, d->dev_num);
err_class_del:
    class_destroy(d->cls);
err_cdev_del:
    cdev_del(&d->cdev);
err_unreg_chrdev:
    unregister_chrdev_region(d->dev_num, 1);
err_iounmap:
    if (d->led_base)
        iounmap(d->led_base);
    if (d->btn_base)
        iounmap(d->btn_base);
    if (led_np)
        of_node_put(led_np);
err_put_btn_np:
    if (btn_np)
        of_node_put(btn_np);
err_free:
    kfree(d);
    g_c32_dev = NULL;
    return ret;
}

static void __exit c32_gpio_exit(void)
{
    struct crc32_gpio_dev *d = g_c32_dev;

    if (!d)
        return;

    if (d->btn_base) {
        iowrite32(0x00U, d->btn_base + XGPIO_GIER_OFF);
        iowrite32(0x00U, d->btn_base + XGPIO_IPIER_OFF);
    }

    if (d->irq_requested)
        free_irq(d->btn_irq, d);

    del_timer_sync(&d->blink_timer);

    if (d->led_base) {
        iowrite32(0x00U, d->led_base + XGPIO_DATA_OFF);
        iounmap(d->led_base);
    }
    if (d->btn_base)
        iounmap(d->btn_base);

    device_destroy(d->cls, d->dev_num);
    class_destroy(d->cls);
    cdev_del(&d->cdev);
    unregister_chrdev_region(d->dev_num, 1);
    kfree(d);
    g_c32_dev = NULL;

    pr_info("%s: unloaded\n", DEV_NAME);
}

module_init(c32_gpio_init);
module_exit(c32_gpio_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("CRC32 HW/SW Co-Design PS Team");
MODULE_DESCRIPTION("Zynq-7000 AXI GPIO Button IRQ and Status LED Driver");