// SPDX-License-Identifier: GPL-2.0
/*
 * Deliberate bugs, so the tests can show that the debug kernel and the log
 * check would have reported one. Only built for the debug kernel.
 */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>

static int bug;
module_param(bug, int, 0);

static DEFINE_MUTEX(a);
static DEFINE_MUTEX(b);

static int __init selfcheck_init(void)
{
	char *p;

	switch (bug) {
	case 1:	/* use after free: KASAN */
		p = kmalloc(32, GFP_KERNEL);
		if (!p)
			return -ENOMEM;
		kfree(p);
		pr_info("read %d\n", READ_ONCE(*p));
		break;
	case 2:	/* two locks in both orders: lockdep */
		mutex_lock(&a);
		mutex_lock(&b);
		mutex_unlock(&b);
		mutex_unlock(&a);
		mutex_lock(&b);
		mutex_lock(&a);
		mutex_unlock(&a);
		mutex_unlock(&b);
		break;
	case 3:	/* lost memory: kmemleak */
		p = kmalloc(32, GFP_KERNEL);
		OPTIMIZER_HIDE_VAR(p);
		p = NULL;
		break;
	}
	return 0;
}

static void __exit selfcheck_exit(void)
{
}

module_init(selfcheck_init);
module_exit(selfcheck_exit);
MODULE_DESCRIPTION("Deliberate bugs for checking the test setup");
MODULE_LICENSE("GPL");
