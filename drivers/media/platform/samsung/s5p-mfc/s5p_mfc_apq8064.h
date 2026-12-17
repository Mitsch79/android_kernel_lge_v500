/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef S5P_MFC_APQ8064_H
#define S5P_MFC_APQ8064_H

#include <linux/sizes.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-dma-sg.h>
#include <media/videobuf2-v4l2.h>

#define APQ8064_MFC_FIRMWARE_IOVA SZ_128K
#define APQ8064_MFC_FIRMWARE_CONTEXT (800 * SZ_1K)
#define APQ8064_MFC_BOOT_RATE 48000000UL

struct s5p_mfc_apq8064_buffer {
	struct vb2_v4l2_buffer v4l2;
	dma_addr_t iova[VIDEO_MAX_PLANES];
	size_t size[VIDEO_MAX_PLANES];
};

struct s5p_mfc_dev;
struct s5p_mfc_ctx;
struct s5p_mfc_priv_buf;
struct device;

static inline struct s5p_mfc_apq8064_buffer *to_apq8064_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct s5p_mfc_apq8064_buffer, v4l2);
}

static inline dma_addr_t s5p_mfc_plane_dma_addr(struct vb2_buffer *vb, unsigned int plane)
{
	if (vb->vb2_queue->mem_ops == &vb2_dma_sg_memops)
		return to_apq8064_buffer(vb)->iova[plane];
	return vb2_dma_contig_plane_dma_addr(vb, plane);
}

/* Encoder OUTPUT DMABUF offsets are checked in buf_prepare before hardware use. */
static inline dma_addr_t s5p_mfc_enc_raw_dma_addr(struct vb2_buffer *vb, unsigned int plane)
{
	dma_addr_t addr = s5p_mfc_plane_dma_addr(vb, plane);

	if (vb->vb2_queue->mem_ops == &vb2_dma_sg_memops &&
	    vb->memory == VB2_MEMORY_DMABUF)
		addr += vb->planes[plane].data_offset;
	return addr;
}

int s5p_mfc_apq8064_begin(struct s5p_mfc_dev *dev);
void s5p_mfc_apq8064_end(struct s5p_mfc_dev *dev);
int s5p_mfc_apq8064_init_opp(struct device *dev);
int s5p_mfc_apq8064_set_rate(struct s5p_mfc_dev *dev, unsigned long rate);
int s5p_mfc_apq8064_set_stream_rate(struct s5p_mfc_ctx *ctx);
int s5p_mfc_apq8064_reset(struct s5p_mfc_dev *dev);
void s5p_mfc_apq8064_log_startup_fault(struct s5p_mfc_dev *dev);
int s5p_mfc_apq8064_alloc_priv(struct s5p_mfc_dev *dev, struct s5p_mfc_priv_buf *buffer);
int s5p_mfc_apq8064_alloc_scratch(struct s5p_mfc_dev *dev, struct s5p_mfc_priv_buf *buffer);
void s5p_mfc_apq8064_free_priv(struct s5p_mfc_dev *dev, struct s5p_mfc_priv_buf *buffer);
int s5p_mfc_apq8064_map_buffer(struct vb2_buffer *vb);
void s5p_mfc_apq8064_unmap_buffer(struct vb2_buffer *vb);

#endif
