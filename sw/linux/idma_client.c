#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/pagemap.h>
#include "idma_common.h"

#define CLIENT_NAME "idma"

static struct dma_chan *dma_chan;

/* Job Context Structure to track in-flight transfers */
struct idma_job_ctx {
    bool in_use;
    struct completion comp;
    
    unsigned int mode;
    
    /* Source cleanup tracking */
    struct page **src_pages;
    struct scatterlist *src_sg;
    int src_n_pages;
    int src_n_ents;

    /* Dest cleanup tracking */
    struct page **dst_pages;
    struct scatterlist *dst_sg;
    int dst_n_pages;
    int dst_n_ents;
};

/* File private data to hold the job array */
struct idma_client_buf {
    struct idma_job_ctx jobs[MAX_IDMA_JOBS];
};

/* 
 * Callback: Called when the backend finishes the job 
 */
static void dma_callback_func(void *param)
{
    struct completion *comp = param;
    complete(comp);
}

/* 
 * Helper: Create Scatter-Gather list from User Pages
 */
static int pin_and_map_buffer(unsigned long user_addr, size_t len, int write,
                              struct page ***pages_out, struct scatterlist **sg_out, 
                              int *n_pages, int *n_ents)
{
    struct page **pages;
    struct scatterlist *sg;
    int ret, i;
    unsigned long start = user_addr;
    unsigned long end = user_addr + len;
    unsigned long page_count = (end >> PAGE_SHIFT) - (start >> PAGE_SHIFT) + 1;

    /* Allocate array to hold page pointers */
    pages = kvmalloc_array(page_count, sizeof(struct page *), GFP_KERNEL);
    if (!pages) return -ENOMEM;

    /* Pin User Pages (Locks them in RAM) */
    /* Note: FOLL_WRITE if DMA writes TO memory. */
    ret = pin_user_pages_fast(user_addr, page_count, 
                              write ? FOLL_WRITE | FOLL_FORCE : FOLL_FORCE, 
                              pages);
    if (ret < 0) {
        kvfree(pages);
        return ret;
    }
    *n_pages = ret;

    /* Allocate Scatter-Gather List */
    sg = kvmalloc_array(*n_pages, sizeof(struct scatterlist), GFP_KERNEL);
    if (!sg) {
        unpin_user_pages(pages, *n_pages);
        kvfree(pages);
        return -ENOMEM;
    }

    sg_init_table(sg, *n_pages);
    for (i = 0; i < *n_pages; i++) {
        /* Handle first/last page offset if buffer isn't page-aligned */
        unsigned int offset = (i == 0) ? (user_addr & ~PAGE_MASK) : 0;
        unsigned int p_len = PAGE_SIZE - offset;
        if (i == *n_pages - 1) {
            /* Last page might be partial */
            unsigned int end_offset = (user_addr + len) & ~PAGE_MASK;
            if (end_offset) p_len = end_offset - offset;
        }
        sg_set_page(&sg[i], pages[i], p_len, offset);
    }

    /* Map SG to DMA Addresses */
    *n_ents = dma_map_sg(dma_chan->device->dev, sg, *n_pages, 
                         write ? DMA_FROM_DEVICE : DMA_TO_DEVICE);
    
    *pages_out = pages;
    *sg_out = sg;
    return 0;
}

static long my_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct idma_client_buf *cbuf = file->private_data;

    if (!dma_chan) return -ENODEV;

    if (cmd == IOCTL_DMA_SUBMIT_ASYNC) {
        struct idma_ioctl_data data;
        struct idma_job_ctx *ctx;
        struct dma_async_tx_descriptor *tx = NULL;
        struct dma_slave_config cfg = {0};
        int ret = 0;

        if (copy_from_user(&data, (void __user *)arg, sizeof(data))) return -EFAULT;
        if (data.job_id < 0 || data.job_id >= MAX_IDMA_JOBS) return -EINVAL;

        ctx = &cbuf->jobs[data.job_id];
        if (ctx->in_use) return -EBUSY; /* Job ID is currently flying */

        ctx->in_use = true;
        ctx->mode = data.mode;
        reinit_completion(&ctx->comp);

        /* Reset tracking arrays */
        ctx->src_pages = NULL; ctx->src_sg = NULL;
        ctx->dst_pages = NULL; ctx->dst_sg = NULL;

        /* --- SETUP BASED ON MODE --- */
        if (data.mode == MODE_MEM_TO_MEM) {
            ret = pin_and_map_buffer(data.src_ptr, data.len, 0, &ctx->src_pages, &ctx->src_sg, &ctx->src_n_pages, &ctx->src_n_ents);
            if (ret) goto err_out;

            ret = pin_and_map_buffer(data.dst_ptr, data.len, 1, &ctx->dst_pages, &ctx->dst_sg, &ctx->dst_n_pages, &ctx->dst_n_ents);
            if (ret) goto err_out;

            tx = dmaengine_prep_dma_memcpy(dma_chan, 
                                           sg_dma_address(ctx->dst_sg), 
                                           sg_dma_address(ctx->src_sg), 
                                           data.len, 
                                           DMA_CTRL_ACK | DMA_PREP_INTERRUPT);

        } else if (data.mode == MODE_MEM_TO_STREAM) {
            cfg.direction = DMA_MEM_TO_DEV;
            cfg.dst_addr = 0;
            cfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_8_BYTES;
            dmaengine_slave_config(dma_chan, &cfg);

            ret = pin_and_map_buffer(data.src_ptr, data.len, 0, &ctx->src_pages, &ctx->src_sg, &ctx->src_n_pages, &ctx->src_n_ents);
            if (ret) goto err_out;

            tx = dmaengine_prep_slave_sg(dma_chan, ctx->src_sg, ctx->src_n_ents, 
                                         DMA_MEM_TO_DEV, DMA_CTRL_ACK | DMA_PREP_INTERRUPT);

        } else if (data.mode == MODE_STREAM_TO_MEM) {
            cfg.direction = DMA_DEV_TO_MEM;
            cfg.src_addr = 0;
            cfg.src_addr_width = DMA_SLAVE_BUSWIDTH_8_BYTES;
            dmaengine_slave_config(dma_chan, &cfg);

            ret = pin_and_map_buffer(data.dst_ptr, data.len, 1, &ctx->dst_pages, &ctx->dst_sg, &ctx->dst_n_pages, &ctx->dst_n_ents);
            if (ret) goto err_out;

            tx = dmaengine_prep_slave_sg(dma_chan, ctx->dst_sg, ctx->dst_n_ents, 
                                         DMA_DEV_TO_MEM, DMA_CTRL_ACK | DMA_PREP_INTERRUPT);
        }

        if (!tx) {
            ret = -EIO;
            goto err_out;
        }

        /* --- SUBMIT & RETURN INSTANTLY --- */
        tx->callback = dma_callback_func;
        tx->callback_param = &ctx->comp;

        dmaengine_submit(tx);
        dma_async_issue_pending(dma_chan);

        return 0;

err_out:
        /* Partial cleanup if mapping fails mid-way */
        if (ctx->src_pages) {
            dma_unmap_sg(dma_chan->device->dev, ctx->src_sg, ctx->src_n_pages, DMA_TO_DEVICE);
            unpin_user_pages(ctx->src_pages, ctx->src_n_pages);
            kvfree(ctx->src_sg); kvfree(ctx->src_pages);
        }
        if (ctx->dst_pages) {
            dma_unmap_sg(dma_chan->device->dev, ctx->dst_sg, ctx->dst_n_pages, DMA_FROM_DEVICE);
            unpin_user_pages(ctx->dst_pages, ctx->dst_n_pages);
            kvfree(ctx->dst_sg); kvfree(ctx->dst_pages);
        }
        ctx->in_use = false;
        return ret;
    }

    if (cmd == IOCTL_DMA_WAIT) {
        int job_id;
        struct idma_job_ctx *ctx;

        if (copy_from_user(&job_id, (void __user *)arg, sizeof(job_id))) return -EFAULT;
        if (job_id < 0 || job_id >= MAX_IDMA_JOBS) return -EINVAL;

        ctx = &cbuf->jobs[job_id];
        if (!ctx->in_use) return -EINVAL; /* Waiting on idle ID */

        /* Wait for completion */
        if (!wait_for_completion_timeout(&ctx->comp, msecs_to_jiffies(5000))) {
            dmaengine_terminate_all(dma_chan);
            pr_warn("[iDMA][Frontend] Job %d Timed out!\n", job_id);
	    	// TODO: Return some error here.
		}

        /* --- CLEANUP --- */
        if (ctx->mode == MODE_MEM_TO_MEM || ctx->mode == MODE_MEM_TO_STREAM) {
            dma_unmap_sg(dma_chan->device->dev, ctx->src_sg, ctx->src_n_pages, DMA_TO_DEVICE);
            unpin_user_pages(ctx->src_pages, ctx->src_n_pages);
            kvfree(ctx->src_sg);
            kvfree(ctx->src_pages);
        }
        
        if (ctx->mode == MODE_MEM_TO_MEM || ctx->mode == MODE_STREAM_TO_MEM) {
            dma_unmap_sg(dma_chan->device->dev, ctx->dst_sg, ctx->dst_n_pages, DMA_FROM_DEVICE);
            unpin_user_pages(ctx->dst_pages, ctx->dst_n_pages);
            kvfree(ctx->dst_sg);
            kvfree(ctx->dst_pages);
        }

        ctx->in_use = false; /* Free the ID for reuse! */
        return 0;
    }

    return -EINVAL;
}

static int idma_open(struct inode *inode, struct file *file)
{
    struct idma_client_buf *cbuf;
    int i;

    cbuf = kzalloc(sizeof(*cbuf), GFP_KERNEL);
    if (!cbuf) return -ENOMEM;

    for (i = 0; i < MAX_IDMA_JOBS; i++) {
        init_completion(&cbuf->jobs[i].comp);
    }

    file->private_data = cbuf;
    return 0;
}

static int idma_release(struct inode *inode, struct file *file)
{
    struct idma_client_buf *cbuf = file->private_data;
    if (cbuf) kfree(cbuf);
    return 0;
}

static const struct file_operations my_fops = {
    .owner = THIS_MODULE,
	.open = idma_open,
    .release = idma_release,
    .unlocked_ioctl = my_ioctl,
};

static struct miscdevice my_misc_dev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "idma",
    .fops = &my_fops,
};

static bool idma_filter_fn(struct dma_chan *chan, void *param)
{
    /* Check if the device attached to this channel has our provider's name */
    if (chan->device && chan->device->dev && chan->device->dev->driver) {
        if (strcmp(chan->device->dev->driver->name, "idma-provider") == 0) {
            return true;
        }
    }
    return false; // Not iDMA driver, keep looking.
}

static int __init idma_client_init(void)
{
    dma_cap_mask_t mask;
    
    // Ask for a channel that supports MEMCPY and SLAVE
    dma_cap_zero(mask);
    dma_cap_set(DMA_MEMCPY, mask);
    dma_cap_set(DMA_SLAVE, mask);

    // Request ANY channel matching mask
    dma_chan = dma_request_channel(mask, idma_filter_fn, NULL);
    if (!dma_chan) {
        pr_err("No DMA channel found!\n");
        return -ENODEV;
    }

    pr_info("[iDMA][Frontend] iDMA client loaded.\n");

    return misc_register(&my_misc_dev);
}

static void __exit idma_client_exit(void)
{
    if (dma_chan) dma_release_channel(dma_chan);
    misc_deregister(&my_misc_dev);
}

module_init(idma_client_init);
module_exit(idma_client_exit);
MODULE_LICENSE("GPL");
