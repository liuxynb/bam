#include "ioctl.h"
#include "list.h"
#include "ctrl.h"
#include "map.h"
#include <linux/module.h>
#include <linux/dma-buf.h>
#include <linux/anon_inodes.h>
#include <linux/dma-mapping.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/fs.h>
#include <linux/err.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <asm/io.h>
#include <asm/errno.h>
#include <asm/page.h>

#define DRIVER_NAME         "libnvm helper"
#define PCI_CLASS_NVME      0x010802
#define PCI_CLASS_NVME_MASK 0xffffff


MODULE_AUTHOR("Jonas Markussen <jonassm@ifi.uio.no>");
MODULE_DESCRIPTION("Set up DMA mappings for userspace buffers");
MODULE_LICENSE("Dual BSD/GPL");
MODULE_VERSION("0.3");


/* Define a filter for selecting devices we are interested in */
static const struct pci_device_id id_table[] = 
{
    { PCI_DEVICE_CLASS(PCI_CLASS_NVME, PCI_CLASS_NVME_MASK) },
    { 0 }
};


/* Reference to the first character device */
static dev_t dev_first;


/* Device class */
static struct class* dev_class;


/* List of controller devices */
static struct list ctrl_list;


/* List of mapped host memory */
static struct list host_list;


/* List of mapped device memory */
static struct list device_list;


/* Number of devices */
static int max_num_ctrls = 64;
module_param(max_num_ctrls, int, 0);
MODULE_PARM_DESC(max_num_ctrls, "Number of controller devices");

static int curr_ctrls = 0;


static int mmap_registers(struct file* file, struct vm_area_struct* vma)
{
    struct ctrl* ctrl = NULL;

    ctrl = ctrl_find_by_inode(&ctrl_list, file->f_inode);
    if (ctrl == NULL)
    {
        printk(KERN_CRIT "Unknown controller reference\n");
        return -EBADF;
    }

    if (vma->vm_end - vma->vm_start > pci_resource_len(ctrl->pdev, 0))
    {
        printk(KERN_WARNING "Invalid range size\n");
        return -EINVAL;
    }

    vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
    return vm_iomap_memory(vma, pci_resource_start(ctrl->pdev, 0), vma->vm_end - vma->vm_start);
}



#if defined(_CUDA) && IS_ENABLED(CONFIG_DMA_SHARED_BUFFER)
/* A static attachment pins the export until the last mapping fd is closed. */
struct imported_buffer {
    struct dma_buf_attachment *attachment;
    struct sg_table *sgt;
};

static void release_import(struct imported_buffer *import)
{
    struct dma_buf *buf = import->attachment->dmabuf;
    dma_buf_unmap_attachment(import->attachment, import->sgt, DMA_BIDIRECTIONAL);
    dma_buf_detach(buf, import->attachment);
    dma_buf_put(buf);
    kfree(import);
}

static int close_import(struct inode *inode, struct file *file)
{
    release_import(file->private_data);
    return 0;
}

static const struct file_operations import_ops = {
    .owner = THIS_MODULE,
    .release = close_import,
};

static long import_dmabuf(struct ctrl *ctrl, unsigned long arg)
{
    const unsigned long page_bytes = SZ_64K;
    struct nvm_ioctl_dmabuf req;
    struct dma_buf *buf;
    struct imported_buffer *import;
    struct scatterlist *sg;
    u64 __user *out;
    unsigned int i, count = 0;
    int rc;

    /* BaM can share one address list across its controllers. DMA-BUF DMA
     * addresses are only valid on the specific importer. */
    if (max_num_ctrls != 1)
        return -EOPNOTSUPP;
    if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
        return -EFAULT;
    buf = dma_buf_get(req.fd);
    if (IS_ERR(buf))
        return PTR_ERR(buf);
    rc = -EINVAL;
    if (!req.n_pages || buf->size != (u64)req.n_pages * page_bytes)
        goto put;
    rc = -ENOMEM;
    import = kzalloc(sizeof(*import), GFP_KERNEL);
    if (!import)
        goto put;
    import->attachment = dma_buf_attach(buf, &ctrl->pdev->dev);
    if (IS_ERR(import->attachment)) {
        rc = PTR_ERR(import->attachment);
        goto free_import;
    }
    import->sgt = dma_buf_map_attachment(import->attachment, DMA_BIDIRECTIONAL);
    if (IS_ERR(import->sgt)) {
        rc = PTR_ERR(import->sgt);
        goto detach;
    }
    out = u64_to_user_ptr(req.ioaddrs);
    for_each_sg(import->sgt->sgl, sg, import->sgt->nents, i) {
        u64 offset, length = sg_dma_len(sg);
        if (!IS_ALIGNED(length, page_bytes) || !IS_ALIGNED(sg_dma_address(sg), PAGE_SIZE))
            goto invalid;
        for (offset = 0; offset < length; offset += page_bytes) {
            if (count >= req.n_pages)
                goto invalid;
            if (put_user((u64)sg_dma_address(sg) + offset, out + count)) {
                rc = -EFAULT;
                goto release;
            }
            ++count;
        }
    }
    if (count != req.n_pages)
        goto invalid;
    rc = anon_inode_getfd("bam-dmabuf", &import_ops, import, O_RDONLY | O_CLOEXEC);
    if (rc >= 0)
        return rc;
    goto release;
invalid:
    rc = -EINVAL;
release:
    release_import(import);
    return rc;
detach:
    dma_buf_detach(buf, import->attachment);
free_import:
    kfree(import);
put:
    dma_buf_put(buf);
    return rc;
}
#endif

static long map_ioctl(struct file* file, unsigned int cmd, unsigned long arg)
{
    long retval = 0;
    struct ctrl* ctrl = NULL;
    struct nvm_ioctl_map request;
    struct map* map = NULL;
    u64 addr;

    ctrl = ctrl_find_by_inode(&ctrl_list, file->f_inode);
    if (ctrl == NULL)
    {
        printk(KERN_CRIT "Unknown controller reference\n");
        return -EBADF;
    }

    switch (cmd)
    {
        case NVM_MAP_HOST_MEMORY:
            if (copy_from_user(&request, (void __user*) arg, sizeof(request)))
            {
                return -EFAULT;
            }

            map = map_userspace(&host_list, ctrl, request.vaddr_start, request.n_pages);

            if (!IS_ERR_OR_NULL(map))
            {
                if (copy_to_user((void __user*) request.ioaddrs, map->addrs, map->n_addrs * sizeof(uint64_t)))
                {
                    return -EFAULT;
                }
                retval = 0;
            }
            else 
            {
                retval = PTR_ERR(map);
            }
            break;

#ifdef _CUDA
#if IS_ENABLED(CONFIG_DMA_SHARED_BUFFER)
        case NVM_MAP_DMABUF:
            return import_dmabuf(ctrl, arg);
#endif
        case NVM_MAP_DEVICE_MEMORY:
            if (copy_from_user(&request, (void __user*) arg, sizeof(request)))
            {
                return -EFAULT;
            }

            map = map_device_memory(&device_list, ctrl, request.vaddr_start, request.n_pages, &ctrl_list);

            if (!IS_ERR_OR_NULL(map))
            {
                if (copy_to_user((void __user*) request.ioaddrs, map->addrs, map->n_addrs * sizeof(uint64_t)))
                {
                    return -EFAULT;
                }
                retval = 0;
            }
            else 
            {
                retval = PTR_ERR(map);
            }
            break;
#endif

        case NVM_UNMAP_MEMORY:
            if (copy_from_user(&addr, (void __user*) arg, sizeof(u64)))
            {
                return -EFAULT;
            }

            map = map_find(&host_list, addr);
            if (map != NULL)
            {
                unmap_and_release(map);
                break;
            }

#ifdef _CUDA
            map = map_find(&device_list, addr);
            if (map != NULL)
            {
                unmap_and_release(map);
                break;
            }
#endif
            retval = -EINVAL;
            printk(KERN_WARNING "Mapping for address %llx not found\n", addr);
            break;

        default:
            printk(KERN_NOTICE "Unknown ioctl command from process %d: %u\n",
                    current->pid, cmd);
            retval = -EINVAL;
            break;
    }

    return retval;
}



/* Define file operations for device file */
static const struct file_operations dev_fops = 
{
    .owner = THIS_MODULE,
    .unlocked_ioctl = map_ioctl,
    .mmap = mmap_registers,
};


static int add_pci_dev(struct pci_dev* dev, const struct pci_device_id* id)
{
    int err;
    struct ctrl* ctrl = NULL;

    if (curr_ctrls >= max_num_ctrls)
    {
        printk(KERN_NOTICE "Maximum number of controller devices added\n");
        return 0;
    }

    printk(KERN_INFO "Adding controller device: %02x:%02x.%1x",
            dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn));

    // Create controller reference
    ctrl = ctrl_get(&ctrl_list, dev_class, dev, curr_ctrls);
    if (IS_ERR(ctrl))
    {
        return PTR_ERR(ctrl);
    }

    // Get a reference to device memory
    err = pci_request_region(dev, 0, DRIVER_NAME);
    if (err != 0)
    {
        ctrl_put(ctrl);
        printk(KERN_ERR "Failed to get controller register memory\n");
        return err;
    }

    // Enable PCI device
    err = pci_enable_device(dev);
    if (err < 0)
    {
        pci_release_region(dev, 0);
        ctrl_put(ctrl);
        printk(KERN_ERR "Failed to enable controller\n");
        return err;
    }

    // Create character device file
    err = ctrl_chrdev_create(ctrl, dev_first, &dev_fops);
    if (err != 0)
    {
        pci_disable_device(dev);
        pci_release_region(dev, 0);
        ctrl_put(ctrl);
        return err;
    }

    // Enable DMA
    if (dma_set_mask_and_coherent(&dev->dev, DMA_BIT_MASK(64)))
        dev_warn(&dev->dev, "64-bit DMA unavailable\n");
    pci_set_master(dev);

    ++curr_ctrls;
    return 0;
}


static void remove_pci_dev(struct pci_dev* dev)
{
    struct ctrl* ctrl = NULL;
    printk(KERN_DEBUG DRIVER_NAME " Starting remove_pci_dev\n");
    if (dev == NULL)
    {
        printk(KERN_WARNING "Remove controller device was invoked with NULL\n");
        return;
    }

    --curr_ctrls;

    // Find controller reference
    ctrl = ctrl_find_by_pci_dev(&ctrl_list, dev);
    ctrl_put(ctrl);

    // Release device memory
    pci_release_region(dev, 0);

    // Disable PCI device
    pci_clear_master(dev);
    pci_disable_device(dev);

    printk(KERN_DEBUG "Controller device removed: %02x:%02x.%1x\n",
            dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn));
}


static unsigned long clear_map_list(struct list* list)
{
    unsigned long i = 0;
    struct list_node* ptr = list_next(&list->head);
    struct map* map;

    while (ptr != NULL)
    {
        map = container_of(ptr, struct map, list);
        unmap_and_release(map);
        ++i;

        ptr = list_next(&list->head);
    }

    return i;
}



/* Define driver operations we support */
static struct pci_driver driver = 
{
    .name = DRIVER_NAME,
    .id_table = id_table,
    .probe = add_pci_dev,
    .remove = remove_pci_dev,
};


static int __init libnvm_helper_entry(void)
{
    int err;

    list_init(&ctrl_list);
    list_init(&host_list);
    list_init(&device_list);

    // Set up character device creation
    err = alloc_chrdev_region(&dev_first, 0, max_num_ctrls, DRIVER_NAME);
    if (err < 0)
    {
        printk(KERN_CRIT "Failed to allocate character device region\n");
        return err;
    }

    // Create character device class
    dev_class = class_create(THIS_MODULE, DRIVER_NAME);
    if (IS_ERR(dev_class))
    {
        unregister_chrdev_region(dev_first, max_num_ctrls);
        printk(KERN_CRIT "Failed to create character device class\n");
        return PTR_ERR(dev_class);
    }

    // Register as PCI driver
    err = pci_register_driver(&driver);
    if (err != 0)
    {
        class_destroy(dev_class);
        unregister_chrdev_region(dev_first, max_num_ctrls);
        printk(KERN_ERR "Failed to register as PCI driver\n");
        return err;
    }

    printk(KERN_DEBUG DRIVER_NAME " loaded\n");
    return 0;
}
module_init(libnvm_helper_entry);


static void __exit libnvm_helper_exit(void)
{
    unsigned long remaining = 0;

    remaining = clear_map_list(&device_list);
    if (remaining != 0)
    {
        printk(KERN_NOTICE "%lu GPU memory mappings were still in use on unload\n", remaining);
    }

    remaining = clear_map_list(&host_list);
    if (remaining != 0)
    {
        printk(KERN_NOTICE "%lu host memory mappings were still in use on unload\n", remaining);
    }
    printk(KERN_DEBUG DRIVER_NAME " Before pci_unregister_driver\n");
    pci_unregister_driver(&driver);
    printk(KERN_DEBUG DRIVER_NAME " After pci_unregister_driver\n");
    class_destroy(dev_class);
    unregister_chrdev_region(dev_first, max_num_ctrls);

    printk(KERN_DEBUG DRIVER_NAME " unloaded\n");
}
module_exit(libnvm_helper_exit);
