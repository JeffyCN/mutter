/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2016 Red Hat Inc.
 * Copyright (C) 2017 Intel Corporation
 * Copyright (C) 2018,2019 DisplayLink (UK) Ltd.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 *
 * Written by:
 *     Jonas Ådahl <jadahl@gmail.com>
 *     Daniel Stone <daniels@collabora.com>
 */

/**
 * MetaWaylandDmaBuf
 *
 * Handles passing DMA-BUFs in Wayland
 *
 * The MetaWaylandDmaBuf namespace contains several objects and functions to
 * handle DMA-BUF buffers that are passed through from clients in Wayland (e.g.
 * using the linux_dmabuf_unstable_v1 protocol).
 */

#include "config.h"

#include "wayland/meta-wayland-dma-buf.h"

#include <drm_fourcc.h>
#include <glib/gstdio.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-renderer.h"
#include "backends/meta-egl-ext.h"
#include "backends/meta-egl.h"
#include "backends/meta-gles3-table.h"
#include "backends/meta-gles3.h"
#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-renderer-native-private.h"
#include "cogl/cogl.h"
#include "cogl/cogl/cogl-texture-2d.h"
#include <fcntl.h>
#include <gbm.h>
#include <xf86drm.h>

#include "backends/native/meta-crtc-kms.h"
#include "backends/meta-renderer-view.h"
#include <unistd.h>

#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif

#include "common/meta-cogl-drm-formats.h"
#include "common/meta-drm-format-helpers.h"
#include "compositor/meta-multi-texture-format-private.h"
#include "meta/meta-backend.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-versions.h"
#include "wayland/meta-wayland-linux-drm-syncobj.h"

#ifdef HAVE_NATIVE_BACKEND
#include "backends/native/meta-drm-buffer-gbm.h"
#include "backends/native/meta-kms-device.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-kms-utils.h"
#include "backends/native/meta-onscreen-native.h"
#include "backends/native/meta-renderer-native.h"
#endif

#include "linux-dmabuf-v1-server-protocol.h"

#define META_WAYLAND_DMA_BUF_MAX_FDS 4

/* Compatible with zwp_linux_dmabuf_feedback_v1.tranche_flags */
typedef enum _MetaWaylandDmaBufTrancheFlags
{
  META_WAYLAND_DMA_BUF_TRANCHE_FLAG_NONE = 0,
  META_WAYLAND_DMA_BUF_TRANCHE_FLAG_SCANOUT = 1,
} MetaWaylandDmaBufTrancheFlags;

typedef enum _MetaWaylandDmaBufTranchePriority
{
  META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_HIGH = 0,
  META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_DEFAULT = 10,
} MetaWaylandDmaBufTranchePriority;

typedef struct _MetaWaylandDmaBufFormat
{
  uint32_t drm_format;
  uint64_t drm_modifier;
  uint16_t table_index;
  /* Not GL-importable by this stack: usable for direct scanout only.
   * Kept out of the default tranche and the v3 modifier events so
   * clients cannot negotiate pairs the compositor would render as
   * the black placeholder in windowed mode. */
  gboolean scanout_only;
} MetaWaylandDmaBufFormat;

typedef struct _MetaWaylandDmaBufTranche
{
  MetaWaylandDmaBufTranchePriority priority;
  dev_t target_device_id;
  GArray *formats;
  MetaWaylandDmaBufTrancheFlags flags;
  uint64_t scanout_crtc_id;
} MetaWaylandDmaBufTranche;

typedef struct _MetaWaylandDmaBufFeedback
{
  dev_t main_device_id;
  GList *tranches;
} MetaWaylandDmaBufFeedback;

typedef struct _MetaWaylandDmaBufSurfaceFeedback
{
  MetaWaylandDmaBufManager *dma_buf_manager;
  MetaWaylandSurface *surface;
  MetaWaylandDmaBufFeedback *feedback;
  GList *resources;
  gulong scanout_candidate_changed_id;
} MetaWaylandDmaBufSurfaceFeedback;

struct _MetaWaylandDmaBufManager
{
  GObject parent;

  MetaWaylandCompositor *compositor;
  dev_t main_device_id;

  GArray *formats;
  MetaAnonymousFile *format_table_file;
  MetaWaylandDmaBufFeedback *default_feedback;
};

struct _MetaWaylandDmaBufBuffer
{
  GObject parent;

  gboolean import_failed;

  MetaWaylandDmaBufManager *manager;

  int width;
  int height;
  uint32_t drm_format;
  uint64_t drm_modifier;
  bool is_y_inverted;
  int fds[META_WAYLAND_DMA_BUF_MAX_FDS];
  uint32_t offsets[META_WAYLAND_DMA_BUF_MAX_FDS];
  uint32_t strides[META_WAYLAND_DMA_BUF_MAX_FDS];
};

G_DEFINE_TYPE (MetaWaylandDmaBufBuffer, meta_wayland_dma_buf_buffer, G_TYPE_OBJECT);

G_DEFINE_TYPE (MetaWaylandDmaBufManager, meta_wayland_dma_buf_manager,
               G_TYPE_OBJECT)

static GQuark quark_dma_buf_surface_feedback;

#ifdef HAVE_NATIVE_BACKEND
static gboolean
should_send_modifiers_native (MetaBackend *backend)
{
  MetaRendererNative *renderer_native;
  MetaGpuKms *gpu_kms;

  renderer_native = META_RENDERER_NATIVE (meta_backend_get_renderer (backend));
  gpu_kms = meta_renderer_native_get_primary_gpu (renderer_native);
  if (!gpu_kms)
    return TRUE;

  return meta_renderer_native_send_modifiers (renderer_native);
}
#endif

static gboolean
should_send_modifiers (MetaBackend *backend)
{
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context =
    clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_context_get_egl_display (cogl_context);

#ifdef HAVE_NATIVE_BACKEND
  if (META_IS_BACKEND_NATIVE (backend))
    return should_send_modifiers_native (backend);
#endif

  return meta_egl_has_extensions (egl,
                                  egl_display,
                                  NULL,
                                  "EGL_EXT_image_dma_buf_import_modifiers",
                                  NULL);
}

#ifdef HAVE_NATIVE_BACKEND
static gboolean
should_send_modifiers_scanout_tranches (MetaBackend *backend)
{
  MetaRendererNative *renderer_native;

  if (!META_IS_BACKEND_NATIVE (backend) || !should_send_modifiers (backend))
    return FALSE;

  renderer_native = META_RENDERER_NATIVE (meta_backend_get_renderer (backend));
  return meta_renderer_native_has_addfb2 (renderer_native);
}
#endif

static gint
compare_tranches (gconstpointer a,
                  gconstpointer b)
{
  const MetaWaylandDmaBufTranche *tranche_a = a;
  const MetaWaylandDmaBufTranche *tranche_b = b;

  if (tranche_a->priority > tranche_b->priority)
    return 1;
  if (tranche_a->priority < tranche_b->priority)
    return -1;
  else
    return 0;
}

static MetaWaylandDmaBufTranche *
meta_wayland_dma_buf_tranche_new (dev_t                             device_id,
                                  GArray                           *formats,
                                  MetaWaylandDmaBufTranchePriority  priority,
                                  MetaWaylandDmaBufTrancheFlags     flags)
{
  MetaWaylandDmaBufTranche *tranche;

  tranche = g_new0 (MetaWaylandDmaBufTranche, 1);
  tranche->target_device_id = device_id;
  tranche->formats = g_array_copy (formats);
  tranche->priority = priority;
  tranche->flags = flags;

  return tranche;
}

static void
meta_wayland_dma_buf_tranche_free (MetaWaylandDmaBufTranche *tranche)
{
  g_clear_pointer (&tranche->formats, g_array_unref);
  g_free (tranche);
}

static MetaWaylandDmaBufTranche *
meta_wayland_dma_buf_tranche_copy (MetaWaylandDmaBufTranche *tranche)
{
  return meta_wayland_dma_buf_tranche_new (tranche->target_device_id,
                                           tranche->formats,
                                           tranche->priority,
                                           tranche->flags);
}

static void
meta_wayland_dma_buf_tranche_send (MetaWaylandDmaBufTranche *tranche,
                                   struct wl_resource       *resource)
{
  struct wl_array target_device_buf;
  dev_t *device_id_ptr;
  struct wl_array formats_array;
  unsigned int i;

  wl_array_init (&target_device_buf);
  device_id_ptr = wl_array_add (&target_device_buf, sizeof (*device_id_ptr));
  *device_id_ptr = tranche->target_device_id;
  zwp_linux_dmabuf_feedback_v1_send_tranche_target_device (resource,
                                                           &target_device_buf);
  wl_array_release (&target_device_buf);
  zwp_linux_dmabuf_feedback_v1_send_tranche_flags (resource, tranche->flags);

  wl_array_init (&formats_array);
  for (i = 0; i < tranche->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (tranche->formats,
                        MetaWaylandDmaBufFormat,
                        i);
      uint16_t *format_index_ptr;

      format_index_ptr = wl_array_add (&formats_array,
                                       sizeof (*format_index_ptr));
      *format_index_ptr = format->table_index;
    }
  zwp_linux_dmabuf_feedback_v1_send_tranche_formats (resource, &formats_array);
  wl_array_release (&formats_array);

  zwp_linux_dmabuf_feedback_v1_send_tranche_done (resource);
}

static void
meta_wayland_dma_buf_feedback_send_format_table (MetaWaylandDmaBufFeedback *feedback,
                                                 MetaWaylandDmaBufManager  *dma_buf_manager,
                                                 struct wl_resource        *resource)
{
  size_t size;
  int fd;

  fd = meta_anonymous_file_open_fd (dma_buf_manager->format_table_file,
                                    META_ANONYMOUS_FILE_MAPMODE_PRIVATE);
  size = meta_anonymous_file_size (dma_buf_manager->format_table_file);
  zwp_linux_dmabuf_feedback_v1_send_format_table (resource, fd, size);
  meta_anonymous_file_close_fd (fd);
}

static void
meta_wayland_dma_buf_feedback_send (MetaWaylandDmaBufFeedback *feedback,
                                    MetaWaylandDmaBufManager  *dma_buf_manager,
                                    struct wl_resource        *resource)
{
  struct wl_array main_device_buf;
  dev_t *device_id_ptr;

  wl_array_init (&main_device_buf);
  device_id_ptr = wl_array_add (&main_device_buf, sizeof (*device_id_ptr));
  *device_id_ptr = feedback->main_device_id;
  zwp_linux_dmabuf_feedback_v1_send_main_device (resource, &main_device_buf);
  wl_array_release (&main_device_buf);

  g_list_foreach (feedback->tranches,
                  (GFunc) meta_wayland_dma_buf_tranche_send,
                  resource);

  zwp_linux_dmabuf_feedback_v1_send_done (resource);
}

static void
meta_wayland_dma_buf_feedback_add_tranche (MetaWaylandDmaBufFeedback *feedback,
                                           MetaWaylandDmaBufTranche  *tranche)
{
  feedback->tranches = g_list_insert_sorted (feedback->tranches, tranche,
                                             compare_tranches);
}

static MetaWaylandDmaBufFeedback *
meta_wayland_dma_buf_feedback_new (dev_t device_id)
{
  MetaWaylandDmaBufFeedback *feedback;

  feedback = g_new0 (MetaWaylandDmaBufFeedback, 1);
  feedback->main_device_id = device_id;

  return feedback;
}

static void
meta_wayland_dma_buf_feedback_free (MetaWaylandDmaBufFeedback *feedback)
{
  g_clear_list (&feedback->tranches,
                (GDestroyNotify) meta_wayland_dma_buf_tranche_free);
  g_free (feedback);
}

static MetaWaylandDmaBufFeedback *
meta_wayland_dma_buf_feedback_copy (MetaWaylandDmaBufFeedback *feedback)
{
  MetaWaylandDmaBufFeedback *new_feedback;

  new_feedback = meta_wayland_dma_buf_feedback_new (feedback->main_device_id);
  new_feedback->tranches =
    g_list_copy_deep (feedback->tranches,
                      (GCopyFunc) meta_wayland_dma_buf_tranche_copy,
                      NULL);

  return new_feedback;
}

typedef struct _Nv12ExtOesAllocData
{
  MetaEgl    *egl;
  MetaGles3  *gles3;
  EGLDisplay  egl_display;
  EGLImageKHR egl_image;
} Nv12ExtOesAllocData;

/* Invoked by cogl with the EXTERNAL texture object created and bound;
 * attach the EGL image holding the whole NV12 buffer so the hardware
 * converts colors while sampling. */
static gboolean
nv12_ext_oes_allocate (CoglTexture2D *texture,
                       gpointer       user_data,
                       GError       **error)
{
  Nv12ExtOesAllocData *data = user_data;
  MetaGles3Table *table = meta_gles3_get_table (data->gles3);

  meta_gles3_ensure_loaded (data->gles3,
                            (gpointer *) &table->glEGLImageTargetTexture2DOES,
                            "glEGLImageTargetTexture2DOES");
  table->glEGLImageTargetTexture2DOES (GL_TEXTURE_EXTERNAL_OES,
                                       data->egl_image);

  return meta_gles3_validate (data->gles3, error);
}

static void
nv12_ext_oes_free (gpointer user_data)
{
  Nv12ExtOesAllocData *data = user_data;

  meta_egl_destroy_image (data->egl, data->egl_display,
                          data->egl_image, NULL);
  g_free (data);
}

/* Mali blobs reject the per-plane GR88 chroma import (EGL_BAD_MATCH)
 * and single-plane R8 imports lose the interleaved chroma layout.
 * Import the whole NV12 buffer as one external-OES EGL image instead:
 * the blob converts BT.601 YUV to RGB while sampling. The attribute
 * list mirrors meta_egl_create_dmabuf_image (whose per-plane imports
 * are proven on this blob): width/height, the DRM fourcc, then the
 * per-plane description and the color hints; the fourcc is mandatory
 * - without it the blob answers EGL_BAD_MATCH. The color space hint
 * is per format family (see the switch below) and the range is
 * narrow/limited, matching decoder output. Besides NV12
 * this importer also serves NV15 (compact 10-bit 4:2:0, recipe
 * proven by libv4l-rkmpp on this blob) and the YU08/YU10 AFBC
 * pseudo-formats (single plane, modifier passed through; the Mali
 * texture unit decompresses AFBC in hardware). */
static gboolean
realize_nv12_ext_oes (MetaWaylandBuffer  *buffer,
                      CoglContext        *cogl_context,
                      MetaEgl            *egl,
                      EGLDisplay          egl_display,
                      GError            **error)
{
  MetaContext *context =
    meta_wayland_compositor_get_context (buffer->compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = META_RENDERER_NATIVE (renderer);
  MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
  Nv12ExtOesAllocData *alloc_data;
  MetaGles3 *gles3 = meta_renderer_native_get_gles3 (renderer_native);
  CoglTexture *texture;
  EGLImageKHR egl_image;
  EGLint attribs[40];
  int n_planes, i;
  gboolean use_modifier;

  for (n_planes = 0; n_planes < META_WAYLAND_DMA_BUF_MAX_FDS; n_planes++)
    {
      if (dma_buf->fds[n_planes] < 0)
        break;
    }
  if (n_planes < 1 || n_planes > 2)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "NV12 buffer has %d planes, expected 1 or 2", n_planes);
      return FALSE;
    }

  /* AFBC buffers arrive with a real modifier that must reach the
   * driver (MPP/weston tag ARM AFBC 16x16+sparse); LINEAR and
   * DRM_FORMAT_MOD_INVALID stay attribute-less per the EGL contract
   * the blob enforces. */
  use_modifier = dma_buf->drm_modifier != DRM_FORMAT_MOD_INVALID &&
                 dma_buf->drm_modifier != DRM_FORMAT_MOD_LINEAR;

  i = 0;
  attribs[i++] = EGL_WIDTH;
  attribs[i++] = dma_buf->width;
  attribs[i++] = EGL_HEIGHT;
  attribs[i++] = dma_buf->height;
  attribs[i++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[i++] = dma_buf->drm_format;
  attribs[i++] = EGL_IMAGE_PRESERVED_KHR;
  attribs[i++] = EGL_TRUE;
  for (n_planes = 0; n_planes < 2; n_planes++)
    {
      if (dma_buf->fds[n_planes] < 0)
        break;
      /* Named per-plane enums only: the families are NOT uniform
       * strides (FD/OFFSET/PITCH step 3, MODIFIER_LO/HI step 2), so
       * any arithmetic stride is one refactor away from the original
       * +n bug (plane 1's fd landing on PLANE0_OFFSET). */
      static const EGLint plane_fd[] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT,
      };
      static const EGLint plane_offset[] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
      };
      static const EGLint plane_pitch[] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
      };
      static const EGLint plane_mod_lo[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
      };
      static const EGLint plane_mod_hi[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
      };

      attribs[i++] = plane_fd[n_planes];
      attribs[i++] = dma_buf->fds[n_planes];
      attribs[i++] = plane_offset[n_planes];
      attribs[i++] = dma_buf->offsets[n_planes];
      attribs[i++] = plane_pitch[n_planes];
      attribs[i++] = dma_buf->strides[n_planes];
      if (use_modifier)
        {
          attribs[i++] = plane_mod_lo[n_planes];
          attribs[i++] = (EGLint) (dma_buf->drm_modifier & 0xffffffff);
          attribs[i++] = plane_mod_hi[n_planes];
          attribs[i++] = (EGLint) (dma_buf->drm_modifier >> 32);
        }
    }
  /* Color hints: the DDK implements 601/709/2020 and full/narrow
   * (mali_egl_dma_buf.c) and falls back to per-format defaults when
   * omitted; explicit hints pin the matrix regardless. 10-bit family
   * (NV15/P010/YU10) = BT.709 (HD/4K content), 8-bit NV12/YU08 =
   * BT.601 (decoder default). */
  switch (dma_buf->drm_format)
    {
    case DRM_FORMAT_NV15:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_YUV420_10BIT:
      attribs[i++] = EGL_YUV_COLOR_SPACE_HINT_EXT;
      attribs[i++] = EGL_ITU_REC709_EXT;
      attribs[i++] = EGL_SAMPLE_RANGE_HINT_EXT;
      attribs[i++] = EGL_YUV_NARROW_RANGE_EXT;
      break;
    default:
      attribs[i++] = EGL_YUV_COLOR_SPACE_HINT_EXT;
      attribs[i++] = EGL_ITU_REC601_EXT;
      attribs[i++] = EGL_SAMPLE_RANGE_HINT_EXT;
      attribs[i++] = EGL_YUV_NARROW_RANGE_EXT;
      break;
    }
  attribs[i++] = EGL_NONE;

  alloc_data = g_new0 (Nv12ExtOesAllocData, 1);
  alloc_data->egl = egl;
  alloc_data->gles3 = gles3;
  alloc_data->egl_display = egl_display;

  egl_image = meta_egl_create_image (egl, egl_display, EGL_NO_CONTEXT,
                                     EGL_LINUX_DMA_BUF_EXT,
                                     (EGLClientBuffer) NULL, attribs,
                                     error);
  if (egl_image == EGL_NO_IMAGE_KHR)
    {
      g_free (alloc_data);
      return FALSE;
    }
  alloc_data->egl_image = egl_image;

  texture = cogl_texture_2d_new_from_egl_image_external (cogl_context,
                                                         dma_buf->width,
                                                         dma_buf->height,
                                                         nv12_ext_oes_allocate,
                                                         alloc_data,
                                                         nv12_ext_oes_free,
                                                         error);
  if (!texture)
    {
      nv12_ext_oes_free (alloc_data);
      return FALSE;
    }

  if (!cogl_texture_allocate (texture, error))
    {
      g_object_unref (texture);
      return FALSE;
    }

  {
    CoglTexture **textures = g_new (CoglTexture *, 1);
    textures[0] = texture;
    buffer->dma_buf.texture =
      meta_multi_texture_new (META_MULTI_TEXTURE_FORMAT_NV12_EXT_OES,
                              textures, 1);
  }
  buffer->is_y_inverted = dma_buf->is_y_inverted;

  return TRUE;
}

static gboolean
dma_buf_realize_texture_inner (MetaWaylandBuffer  *buffer,
                               GError            **error);

static gboolean
meta_wayland_dma_buf_realize_texture (MetaWaylandBuffer  *buffer,
                                      GError            **error)
{
  gboolean ok;

  /* Zero-copy mode: skip GL import entirely. Buffers stay textureless
   * and reach the screen exclusively through direct scanout; windowed
   * YUV surfaces show the placeholder instead. For video-wall style
   * deployments where scanout beats compositing. */
  if (g_getenv ("MUTTER_DMABUF_NO_GL_IMPORT"))
    {
      MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
      MetaContext *context =
        meta_wayland_compositor_get_context (dma_buf->manager->compositor);
      MetaBackend *backend = meta_context_get_backend (context);
      ClutterBackend *clutter_backend =
        meta_backend_get_clutter_backend (backend);
      CoglContext *cogl_context =
        clutter_backend_get_cogl_context (clutter_backend);
      static const uint8_t black[4] = { 0, 0, 0, 255 };
      CoglBitmap *bitmap;
      CoglTexture *tex;

      dma_buf->import_failed = TRUE;

      /* Same placeholder as the import-failure path below: without
       * content the surface stops receiving frame callbacks and the
       * client starves, which also starves the direct-scanout retry
       * loop. */
      bitmap = cogl_bitmap_new_for_data (cogl_context, 1, 1,
                                         COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                                         4, (uint8_t *) black);
      tex = cogl_texture_2d_new_from_bitmap (bitmap);
      g_object_unref (bitmap);
      if (tex)
        {
          CoglTexture **planes = g_new (CoglTexture *, 1);
          planes[0] = tex;
          g_clear_object (&buffer->dma_buf.texture);
          buffer->dma_buf.texture =
            meta_multi_texture_new (META_MULTI_TEXTURE_FORMAT_SIMPLE,
                                    planes, 1);
        }
      return TRUE;
    }

  ok = dma_buf_realize_texture_inner (buffer, error);

  if (!ok)
    {
      MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
      MetaContext *context =
        meta_wayland_compositor_get_context (dma_buf->manager->compositor);
      MetaBackend *backend = meta_context_get_backend (context);
      ClutterBackend *clutter_backend =
        meta_backend_get_clutter_backend (backend);
      CoglContext *cogl_context =
        clutter_backend_get_cogl_context (clutter_backend);
      static const uint8_t black[4] = { 0, 0, 0, 255 };
      CoglBitmap *bitmap;
      CoglTexture *tex;

      dma_buf->import_failed = TRUE;

      /* Placeholder 1x1 black texture: keeps the surface contentful so
       * frame callbacks keep flowing and the direct-scanout attempt is
       * retried every frame. Without it mutter withholds presentation
       * for the contentless surface and the client starves. The
       * scanout path displays the real buffer; the GL fallback shows
       * this placeholder (scaled by the viewport). */
      bitmap = cogl_bitmap_new_for_data (cogl_context, 1, 1,
                                         COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                                         4, (uint8_t *) black);
      tex = cogl_texture_2d_new_from_bitmap (bitmap);
      g_object_unref (bitmap);
      if (tex)
        {
          CoglTexture **planes = g_new (CoglTexture *, 1);
          planes[0] = tex;
          g_clear_object (&buffer->dma_buf.texture);
          buffer->dma_buf.texture =
            meta_multi_texture_new (META_MULTI_TEXTURE_FORMAT_SIMPLE,
                                    planes, 1);
        }
    }

  return ok;
}

static gboolean
dma_buf_realize_texture_inner (MetaWaylandBuffer  *buffer,
                               GError            **error)
{
  MetaContext *context =
    meta_wayland_compositor_get_context (buffer->compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_context_get_egl_display (cogl_context);
  MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
  MetaMultiTextureFormat multi_format;
  CoglPixelFormat cogl_format;
  const MetaFormatInfo *format_info;
  MetaDrmFormatBuf format_buf;

  if (buffer->dma_buf.texture ||
      (buffer->dma_buf.dma_buf && buffer->dma_buf.dma_buf->import_failed))
    return TRUE;

  format_info = meta_format_info_from_drm_format (dma_buf->drm_format);
  if (!format_info)
    {
      g_set_error (error, G_IO_ERROR,
                   G_IO_ERROR_FAILED,
                   "Unsupported buffer format %d", dma_buf->drm_format);
      return FALSE;
    }

  cogl_format = format_info->cogl_format;
  multi_format = format_info->multi_texture_format;

  meta_topic (META_DEBUG_WAYLAND,
              "[dma-buf] wl_buffer@%u DRM format %s "
              "-> MetaMultiTextureFormat %s / CoglPixelFormat %s",
              wl_resource_get_id (meta_wayland_buffer_get_resource (buffer)),
              meta_drm_format_to_string (&format_buf, dma_buf->drm_format),
              meta_multi_texture_format_to_string (multi_format),
              cogl_pixel_format_to_string (cogl_format));

  if (multi_format == META_MULTI_TEXTURE_FORMAT_SIMPLE)
    {
      EGLImageKHR egl_image;
      CoglEglImageFlags flags;
      CoglTexture *cogl_texture;
      uint64_t modifiers[META_WAYLAND_DMA_BUF_MAX_FDS];
      uint32_t n_planes;

      for (n_planes = 0; n_planes < META_WAYLAND_DMA_BUF_MAX_FDS; n_planes++)
        {
          if (dma_buf->fds[n_planes] < 0)
            break;

          modifiers[n_planes] = dma_buf->drm_modifier;
        }

      egl_image = meta_egl_create_dmabuf_image (egl,
                                                egl_display,
                                                dma_buf->width,
                                                dma_buf->height,
                                                dma_buf->drm_format,
                                                n_planes,
                                                dma_buf->fds,
                                                dma_buf->strides,
                                                dma_buf->offsets,
                                                modifiers,
                                                error);
      if (egl_image == EGL_NO_IMAGE_KHR)
        return FALSE;

      flags = COGL_EGL_IMAGE_FLAG_NO_GET_DATA;
      cogl_texture = cogl_texture_2d_new_from_egl_image (cogl_context,
                                                         dma_buf->width,
                                                         dma_buf->height,
                                                         cogl_format,
                                                         egl_image,
                                                         flags,
                                                         error);

      meta_egl_destroy_image (egl, egl_display, egl_image, NULL);

      if (!cogl_texture)
        return FALSE;

      buffer->dma_buf.texture =
        meta_multi_texture_new_simple (cogl_texture);
    }
  else if (multi_format == META_MULTI_TEXTURE_FORMAT_NV12_EXT_OES)
    {
      /* Single-image external-OES route (NV15, YU08, YU10): one
       * whole-buffer EGL image, hardware YUV->RGB at sample time.
       * The per-plane path below cannot express these formats (the
       * pseudo-formats have no per-plane subformat; compact 10-bit
       * plane imports fail EGL_BAD_MATCH on the blob). */
      return realize_nv12_ext_oes (buffer, cogl_context, egl,
                                   egl_display, error);
    }
  else
    {
      CoglTexture **textures;
      g_autoptr (GPtrArray) planes = NULL;
      int n_planes, i;
      const MetaMultiTextureFormatInfo *mt_format_info;

      mt_format_info = meta_multi_texture_format_get_info (multi_format);
      n_planes = mt_format_info->n_planes;

      /* Each EGLImage is a plane in the final CoglMultiPlaneTexture */
      planes = g_ptr_array_new_full (n_planes, g_object_unref);

      for (i = 0; i < n_planes; i++)
        {
          EGLImageKHR egl_image;
          CoglEglImageFlags flags;
          CoglTexture *cogl_texture;
          uint32_t drm_format = 0;
          const MetaFormatInfo *plane_format_info;
          int plane_index = mt_format_info->plane_indices[i];
          CoglPixelFormat subformat = mt_format_info->subformats[i];
          int horizontal_factor = mt_format_info->hsub[i];
          int vertical_factor = mt_format_info->vsub[i];

          plane_format_info = meta_format_info_from_cogl_format (subformat);
          g_return_val_if_fail (plane_format_info != NULL, FALSE);
          drm_format = plane_format_info->drm_format;

          egl_image = meta_egl_create_dmabuf_image (egl,
                                                    egl_display,
                                                    dma_buf->width /
                                                    horizontal_factor,
                                                    dma_buf->height /
                                                    vertical_factor,
                                                    drm_format,
                                                    1,
                                                    &dma_buf->fds[plane_index],
                                                    &dma_buf->strides[plane_index],
                                                    &dma_buf->offsets[plane_index],
                                                    &dma_buf->drm_modifier,
                                                    error);
          if (egl_image == EGL_NO_IMAGE_KHR)
            {
              /* Mali blobs reject per-plane YUV imports outright;
               * fall back to whole-buffer external-OES compositing. */
              if (multi_format == META_MULTI_TEXTURE_FORMAT_NV12)
                {
                  g_clear_error (error);
                  return realize_nv12_ext_oes (buffer, cogl_context,
                                               egl, egl_display, error);
                }
              return FALSE;
            }

          flags = COGL_EGL_IMAGE_FLAG_NO_GET_DATA;
          cogl_texture = cogl_texture_2d_new_from_egl_image (cogl_context,
                                                             dma_buf->width,
                                                             dma_buf->height,
                                                             subformat,
                                                             egl_image,
                                                             flags,
                                                             error);

          meta_egl_destroy_image (egl, egl_display, egl_image, NULL);

          if (!cogl_texture)
            {
              /* Mali blobs reject the per-plane GR88 chroma import;
               * fall back to whole-buffer external-OES compositing. */
              if (multi_format == META_MULTI_TEXTURE_FORMAT_NV12)
                {
                  g_clear_error (error);
                  return realize_nv12_ext_oes (buffer, cogl_context,
                                               egl, egl_display, error);
                }
              return FALSE;
            }

          g_ptr_array_add (planes, cogl_texture);
        }

      textures = (CoglTexture**) g_ptr_array_free (g_steal_pointer (&planes),
                                                   FALSE);
      buffer->dma_buf.texture = meta_multi_texture_new (multi_format,
                                                        textures,
                                                        n_planes);
    }
  buffer->is_y_inverted = dma_buf->is_y_inverted;

  return TRUE;
}

gboolean
meta_wayland_dma_buf_buffer_is_textureless (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  return dma_buf && dma_buf->import_failed;
}

int
meta_wayland_dma_buf_buffer_get_width (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  return dma_buf ? dma_buf->width : 0;
}

int
meta_wayland_dma_buf_buffer_get_height (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  return dma_buf ? dma_buf->height : 0;
}

gboolean
meta_wayland_dma_buf_buffer_attach (MetaWaylandBuffer  *buffer,
                                    MetaMultiTexture  **texture,
                                    GError            **error)
{
  if (!meta_wayland_dma_buf_realize_texture (buffer, error))
    return FALSE;

  g_clear_object (texture);
  *texture = buffer->dma_buf.texture
    ? g_object_ref (buffer->dma_buf.texture)
    : NULL;
  return TRUE;
}

#ifdef HAVE_NATIVE_BACKEND
static struct gbm_bo *
import_scanout_gbm_bo (MetaWaylandDmaBufBuffer  *dma_buf,
                       MetaGpuKms               *gpu_kms,
                       int                       n_planes,
                       uint32_t                  drm_format,
                       gboolean                 *use_modifier,
                       GError                  **error)
{
  struct gbm_device *gbm_device;
  struct gbm_bo *gbm_bo;

  gbm_device = meta_gbm_device_from_gpu (gpu_kms);
  if (!gbm_device)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "No gbm_device available");
      return NULL;
    }

  if (dma_buf->drm_modifier != DRM_FORMAT_MOD_INVALID ||
      n_planes > 1 ||
      dma_buf->offsets[0] > 0)
    {
      struct gbm_import_fd_modifier_data import_with_modifier;

      import_with_modifier = (struct gbm_import_fd_modifier_data) {
        .width = dma_buf->width,
        .height = dma_buf->height,
        .format = drm_format,
        .num_fds = n_planes,
        .modifier = dma_buf->drm_modifier,
      };
      memcpy (import_with_modifier.fds,
              dma_buf->fds,
              sizeof (dma_buf->fds));
      memcpy (import_with_modifier.strides,
              dma_buf->strides,
              sizeof (import_with_modifier.strides));
      memcpy (import_with_modifier.offsets,
              dma_buf->offsets,
              sizeof (import_with_modifier.offsets));

      *use_modifier = TRUE;

      gbm_bo = gbm_bo_import (gbm_device, GBM_BO_IMPORT_FD_MODIFIER,
                              &import_with_modifier,
                              GBM_BO_USE_SCANOUT);
    }
  else
    {
      struct gbm_import_fd_data import_legacy;

      import_legacy = (struct gbm_import_fd_data) {
        .width = dma_buf->width,
        .height = dma_buf->height,
        .format = drm_format,
        .stride = dma_buf->strides[0],
        .fd = dma_buf->fds[0],
      };

      *use_modifier = FALSE;
      gbm_bo = gbm_bo_import (gbm_device, GBM_BO_IMPORT_FD,
                              &import_legacy,
                              GBM_BO_USE_SCANOUT);
    }

  if (!gbm_bo)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "gbm_bo_import failed: %s", g_strerror (errno));
      return NULL;
    }

  return gbm_bo;
}
#endif

static gboolean
has_modifier (GArray   *modifiers,
              uint64_t  drm_modifier)
{
  int i;

  for (i = 0; i < modifiers->len; i++)
    {
      if (drm_modifier == g_array_index (modifiers, uint64_t, i))
        return TRUE;
    }
  return FALSE;
}

#ifdef HAVE_NATIVE_BACKEND
static gboolean
crtc_supports_modifier (MetaCrtcKms *crtc_kms,
                        uint32_t     drm_format,
                        uint64_t     drm_modifier)
{
  MetaKmsPlane *plane = meta_crtc_kms_get_assigned_primary_plane (crtc_kms);
  GArray *crtc_modifiers;

  g_return_val_if_fail (plane, FALSE);

  if (!meta_kms_plane_is_format_supported (plane, drm_format))
    return FALSE;

  if (drm_modifier == DRM_FORMAT_MOD_INVALID)
    return TRUE;

  crtc_modifiers = meta_kms_plane_get_modifiers_for_format (plane, drm_format);
  if (!crtc_modifiers)
    return FALSE;

  return has_modifier (crtc_modifiers, drm_modifier);
}
#endif

CoglScanout *
meta_wayland_dma_buf_try_acquire_scanout (MetaWaylandBuffer     *buffer,
                                          CoglOnscreen          *onscreen,
                                          ClutterStageView      *stage_view,
                                          const graphene_rect_t *src_rect,
                                          const MtkRectangle    *dst_rect)
{
#ifdef HAVE_NATIVE_BACKEND
  MetaWaylandDmaBufBuffer *dma_buf;
  MetaRendererView *renderer_view = META_RENDERER_VIEW (stage_view);
  MetaCrtc *crtc;
  MetaCrtcKms *crtc_kms;
  MetaContext *context;
  MetaBackend *backend;
  MetaRenderer *renderer;
  MetaRendererNative *renderer_native;
  MetaDeviceFile *device_file;
  MetaGpuKms *gpu_kms;
  struct gbm_bo *gbm_bo;
  g_autoptr (MetaDrmBufferGbm) fb = NULL;
  g_autoptr (CoglScanout) scanout = NULL;
  g_autoptr (GError) error = NULL;
  MetaDrmBufferFlags flags;
  const MetaFormatInfo *format_info;
  uint32_t drm_format;
  gboolean use_modifier;
  int n_planes;

  dma_buf = meta_wayland_dma_buf_from_buffer (buffer);
  if (!dma_buf)
    return NULL;

  crtc = meta_renderer_view_get_crtc (renderer_view);
  g_return_val_if_fail (META_IS_CRTC_KMS (crtc), NULL);
  crtc_kms = META_CRTC_KMS (crtc);

  format_info = meta_format_info_from_drm_format (dma_buf->drm_format);

  /* Exotic scanout formats (e.g. Rockchip NV15/NV20) have no entry in
   * the format-info table: display them in their native format,
   * without opaque-substitute logic. */
  drm_format = dma_buf->drm_format;
  if (format_info &&
      format_info->opaque_substitute != DRM_FORMAT_INVALID &&
      crtc_supports_modifier (crtc_kms,
                              format_info->opaque_substitute,
                              dma_buf->drm_modifier))
    {
      drm_format = format_info->opaque_substitute;
    }
  else if (!crtc_supports_modifier (crtc_kms,
                                    dma_buf->drm_format,
                                    dma_buf->drm_modifier))
    {
      meta_topic (META_DEBUG_RENDER,
                  "DRM format 0x%x (0x%lx) not supported by primary plane",
                  dma_buf->drm_format,
                  dma_buf->drm_modifier);
      return NULL;
    }

  context = meta_wayland_compositor_get_context (dma_buf->manager->compositor);
  backend = meta_context_get_backend (context);
  renderer = meta_backend_get_renderer (backend);
  renderer_native = META_RENDERER_NATIVE (renderer);

  for (n_planes = 0; n_planes < META_WAYLAND_DMA_BUF_MAX_FDS; n_planes++)
    {
      if (dma_buf->fds[n_planes] < 0)
        break;
    }

  device_file = meta_renderer_native_get_primary_device_file (renderer_native);
  gpu_kms = meta_renderer_native_get_primary_gpu (renderer_native);
  gbm_bo = import_scanout_gbm_bo (dma_buf,
                                  gpu_kms,
                                  n_planes,
                                  drm_format,
                                  &use_modifier,
                                  &error);
  if (!gbm_bo)
    {
      meta_topic (META_DEBUG_RENDER,
                  "Failed to import scanout gbm_bo: %s", error->message);
      return NULL;
    }

  flags = META_DRM_BUFFER_FLAG_NONE;
  if (!use_modifier)
    flags |= META_DRM_BUFFER_FLAG_DISABLE_MODIFIERS;

  fb = meta_drm_buffer_gbm_new_take (device_file, gbm_bo, flags, &error);
  if (!fb)
    {
      meta_topic (META_DEBUG_RENDER,
                  "Failed to create scanout buffer: %s", error->message);
      gbm_bo_destroy (gbm_bo);
      return NULL;
    }

  scanout = cogl_scanout_new (COGL_SCANOUT_BUFFER (g_steal_pointer (&fb)),
                              dst_rect);
  cogl_scanout_set_src_rect (scanout, src_rect);

  if (!meta_onscreen_native_is_buffer_scanout_compatible (onscreen, scanout))
    {
      meta_topic (META_DEBUG_RENDER,
                  "Buffer not scanout compatible (see also KMS debug topic)");
      return NULL;
    }

  return g_steal_pointer (&scanout);
#else
  return NULL;
#endif
}

static void
buffer_params_add (struct wl_client   *client,
                   struct wl_resource *resource,
                   int32_t             fd,
                   uint32_t            plane_idx,
                   uint32_t            offset,
                   uint32_t            stride,
                   uint32_t            drm_modifier_hi,
                   uint32_t            drm_modifier_lo)
{
  MetaWaylandDmaBufBuffer *dma_buf;
  uint64_t drm_modifier;

  drm_modifier = ((uint64_t) drm_modifier_hi) << 32;
  drm_modifier |= ((uint64_t) drm_modifier_lo) & 0xffffffff;

  dma_buf = wl_resource_get_user_data (resource);
  if (!dma_buf)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                              "params already used");
      return;
    }

  if (plane_idx >= META_WAYLAND_DMA_BUF_MAX_FDS)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                              "out-of-bounds plane index %d",
                              plane_idx);
      return;
    }

  if (dma_buf->fds[plane_idx] != -1)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                              "plane index %d already set",
                              plane_idx);
      return;
    }

  if (dma_buf->drm_modifier != DRM_FORMAT_MOD_INVALID &&
      dma_buf->drm_modifier != drm_modifier)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                              "mismatching modifier between planes");
      return;
    }

  dma_buf->drm_modifier = drm_modifier;
  dma_buf->fds[plane_idx] = fd;
  dma_buf->offsets[plane_idx] = offset;
  dma_buf->strides[plane_idx] = stride;
}

static void
buffer_params_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
buffer_params_destructor (struct wl_resource *resource)
{
  MetaWaylandDmaBufBuffer *dma_buf;

  /* The user-data for our MetaWaylandBuffer is only valid in between adding
   * FDs and creating the buffer; once it is created, we free it out into
   * the wild, where the ref is considered transferred to the wl_buffer. */
  dma_buf = wl_resource_get_user_data (resource);
  if (dma_buf)
    g_object_unref (dma_buf);
}

static void
buffer_destroy (struct wl_client   *client,
                struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static const struct wl_buffer_interface dma_buf_buffer_impl =
{
  buffer_destroy,
};

/**
 * meta_wayland_dma_buf_fds_for_wayland_buffer:
 * @buffer: A #MetaWaylandBuffer object
 *
 * Creates an associated #MetaWaylandDmaBufBuffer for the wayland buffer, which
 * contains just the dma-buf file descriptors.
 *
 * Returns: The new #MetaWaylandDmaBufBuffer (or
 * %NULL if it couldn't be created)
 */
MetaWaylandDmaBufBuffer *
meta_wayland_dma_buf_fds_for_wayland_buffer (MetaWaylandBuffer *buffer)
{
#ifdef HAVE_NATIVE_BACKEND
  MetaContext *context =
    meta_wayland_compositor_get_context (buffer->compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native;
  MetaGpuKms *gpu_kms;
  struct gbm_device *gbm_device;
  struct gbm_bo *gbm_bo;
  MetaWaylandDmaBufBuffer *dma_buf;
  uint32_t i, n_planes;

  if (!META_IS_RENDERER_NATIVE (renderer))
    return NULL;

  renderer_native = META_RENDERER_NATIVE (renderer);
  gpu_kms = meta_renderer_native_get_primary_gpu (renderer_native);
  if (!gpu_kms)
    return NULL;

  gbm_device = meta_gbm_device_from_gpu (gpu_kms);

  gbm_bo = gbm_bo_import (gbm_device,
                          GBM_BO_IMPORT_WL_BUFFER, buffer->resource,
                          GBM_BO_USE_RENDERING);
  if (!gbm_bo)
    return NULL;

  dma_buf = g_object_new (META_TYPE_WAYLAND_DMA_BUF_BUFFER, NULL);

  n_planes = gbm_bo_get_plane_count (gbm_bo);
  for (i = 0; i < n_planes; i++)
    dma_buf->fds[i] = gbm_bo_get_fd_for_plane (gbm_bo, i);
  while (i < META_WAYLAND_DMA_BUF_MAX_FDS)
    dma_buf->fds[i++] = -1;

  gbm_bo_destroy (gbm_bo);
  return dma_buf;
#else
  return NULL;
#endif
}

/**
 * meta_wayland_dma_buf_from_buffer:
 * @buffer: A #MetaWaylandBuffer object
 *
 * Fetches the associated #MetaWaylandDmaBufBuffer from the wayland buffer.
 * This does not *create* a new object, as this happens in the create_params
 * request of linux_dmabuf_unstable_v1.
 *
 * Returns: (transfer none): The corresponding #MetaWaylandDmaBufBuffer (or
 * %NULL if it wasn't a dma_buf-based wayland buffer)
 */
MetaWaylandDmaBufBuffer *
meta_wayland_dma_buf_from_buffer (MetaWaylandBuffer *buffer)
{
  if (!buffer->resource)
    return NULL;

  if (wl_resource_instance_of (buffer->resource, &wl_buffer_interface,
                               &dma_buf_buffer_impl))
    return wl_resource_get_user_data (buffer->resource);

  return buffer->dma_buf.dma_buf;
}

typedef struct _MetaWaylandDmaBufSource
{
  GSource base;

  MetaWaylandDmaBufSourceDispatch dispatch;
  MetaWaylandBuffer *buffer;
  gpointer user_data;

  gpointer fd_tags[META_WAYLAND_DMA_BUF_MAX_FDS];
  int owned_sync_fd[META_WAYLAND_DMA_BUF_MAX_FDS];
} MetaWaylandDmaBufSource;

static gboolean
is_fd_readable (int fd)
{
  GPollFD poll_fd;

  poll_fd.fd = fd;
  poll_fd.events = G_IO_IN;
  poll_fd.revents = 0;

  if (!g_poll (&poll_fd, 1, 0))
    return FALSE;

  return (poll_fd.revents & (G_IO_IN | G_IO_NVAL)) != 0;
}

static gboolean
meta_wayland_dma_buf_source_dispatch (GSource     *base,
                                      GSourceFunc  callback,
                                      gpointer     user_data)
{
  MetaWaylandDmaBufSource *source;
  MetaWaylandDmaBufBuffer *dma_buf;
  gboolean ready;
  uint32_t i;

  source = (MetaWaylandDmaBufSource *) base;
  dma_buf = source->buffer->dma_buf.dma_buf;
  ready = TRUE;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      gpointer fd_tag = source->fd_tags[i];
      int fd;

      if (!fd_tag)
        continue;

      fd = source->owned_sync_fd[i];
      if (fd < 0)
        fd = dma_buf->fds[i];

      if (!is_fd_readable (fd))
        {
          ready = FALSE;
          continue;
        }

      g_source_remove_unix_fd (&source->base, fd_tag);
      source->fd_tags[i] = NULL;
      g_clear_fd (&source->owned_sync_fd[i], NULL);
    }

  if (!ready)
    return G_SOURCE_CONTINUE;

  source->dispatch (source->buffer, source->user_data);

  return G_SOURCE_REMOVE;
}

static void
meta_wayland_dma_buf_source_finalize (GSource *base)
{
  MetaWaylandDmaBufSource *source;
  uint32_t i;

  source = (MetaWaylandDmaBufSource *) base;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      gpointer fd_tag = source->fd_tags[i];

      if (fd_tag)
        {
          g_source_remove_unix_fd (&source->base, fd_tag);
          source->fd_tags[i] = NULL;
          g_clear_fd (&source->owned_sync_fd[i], NULL);
        }
    }

  g_clear_object (&source->buffer);
}

static GSourceFuncs meta_wayland_dma_buf_source_funcs = {
  .dispatch = meta_wayland_dma_buf_source_dispatch,
  .finalize = meta_wayland_dma_buf_source_finalize
};

static MetaWaylandDmaBufSource *
create_source (MetaWaylandBuffer               *buffer,
               MetaWaylandDmaBufSourceDispatch  dispatch,
               gpointer                         user_data)
{
  MetaWaylandDmaBufSource *source;
  int i;

  source =
    (MetaWaylandDmaBufSource *) g_source_new (&meta_wayland_dma_buf_source_funcs,
                                              sizeof (*source));
  g_source_set_name ((GSource *) source, "[mutter] DmaBuf readiness source");

  source->buffer = g_object_ref (buffer);
  source->dispatch = dispatch;
  source->user_data = user_data;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    source->owned_sync_fd[i] = -1;

  return source;
}

static int
get_sync_file (int dma_buf_fd)
{
  struct dma_buf_export_sync_file dbesf = { .flags = DMA_BUF_SYNC_READ };
  int ret;

  do
    {
      ret = ioctl (dma_buf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &dbesf);
    }
  while (ret == -1 && errno == EINTR);

  if (ret == 0)
    return dbesf.fd;

  return -1;
}

/**
 * meta_wayland_dma_buf_create_source:
 * @buffer: A #MetaWaylandBuffer object
 * @dispatch: Callback
 * @user_data: User data for the callback
 *
 * Creates a GSource which will call the specified dispatch callback when all
 * dma-buf file descriptors for the buffer have become readable.
 *
 * Returns: The new GSource (or
 * %NULL if there are no dma-buf file descriptors, or they were all readable
 * already)
 */
GSource *
meta_wayland_dma_buf_create_source (MetaWaylandBuffer               *buffer,
                                    MetaWaylandDmaBufSourceDispatch  dispatch,
                                    gpointer                         user_data)
{
  MetaWaylandDmaBufBuffer *dma_buf;
  MetaWaylandDmaBufSource *source = NULL;
  uint32_t i;

  dma_buf = buffer->dma_buf.dma_buf;
  if (!dma_buf)
    return NULL;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      int fd = dma_buf->fds[i];

      if (fd < 0)
        break;

      if (is_fd_readable (fd))
        continue;

      if (!source)
        source = create_source (buffer, dispatch, user_data);

      source->owned_sync_fd[i] = get_sync_file (fd);
      if (source->owned_sync_fd[i] >= 0)
        fd = source->owned_sync_fd[i];

      source->fd_tags[i] = g_source_add_unix_fd (&source->base, fd, G_IO_IN);
    }

  if (!source)
    return NULL;

  return &source->base;
}

GSource *
meta_wayland_drm_syncobj_create_source (MetaWaylandBuffer                *buffer,
                                        MetaWaylandSyncobjTimeline       *timeline,
                                        uint64_t                          sync_point,
                                        MetaWaylandDmaBufSourceDispatch   dispatch,
                                        gpointer                          user_data)
{
  MetaWaylandDmaBufSource *source = NULL;
  g_autofd int sync_fd = -1;
  g_autoptr(GError) error = NULL;

  sync_fd = meta_wayland_sync_timeline_get_eventfd (timeline, sync_point, &error);
  if (sync_fd < 0)
    {
      g_warning ("Failed to get sync fd: %s", error->message);
      return NULL;
    }

  if (is_fd_readable (sync_fd))
    {
      return NULL;
    }

  source = create_source (buffer, dispatch, user_data);
  if (!source)
    return NULL;

  source->fd_tags[0] = g_source_add_unix_fd (&source->base, sync_fd, G_IO_IN);
  source->owned_sync_fd[0] = g_steal_fd (&sync_fd);

  return &source->base;
}

static void
buffer_params_create_common (struct wl_client   *client,
                             struct wl_resource *params_resource,
                             uint32_t            buffer_id,
                             int32_t             width,
                             int32_t             height,
                             uint32_t            drm_format,
                             uint32_t            flags)
{
  MetaWaylandDmaBufBuffer *dma_buf;
  MetaWaylandBuffer *buffer;
  struct wl_resource *buffer_resource;
  GError *error = NULL;

  dma_buf = wl_resource_get_user_data (params_resource);
  if (!dma_buf)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                              "params already used");
      return;
    }

  /* Calling the 'create' method is the point of no return: after that point,
   * the params object cannot be used. This method must either transfer the
   * ownership of the MetaWaylandDmaBufBuffer to a MetaWaylandBuffer, or
   * destroy it. */
  wl_resource_set_user_data (params_resource, NULL);

  if (dma_buf->fds[0] == -1)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                              "no planes added to params");
      g_object_unref (dma_buf);
      return;
    }

  if ((dma_buf->fds[3] >= 0 || dma_buf->fds[2] >= 0) &&
      (dma_buf->fds[2] == -1 || dma_buf->fds[1] == -1))
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                              "gap in planes added to params");
      g_object_unref (dma_buf);
      return;
    }

  dma_buf->width = width;
  dma_buf->height = height;
  dma_buf->drm_format = drm_format;
  dma_buf->is_y_inverted = !(flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT);

  if (flags & ~ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                              "unknown flags 0x%x supplied", flags);
      g_object_unref (dma_buf);
      return;
    }

  /* Create a new MetaWaylandBuffer wrapping our dmabuf, and immediately try
   * to realize it, so we can give the client success/fail feedback for the
   * import. */
  buffer_resource =
    wl_resource_create (client, &wl_buffer_interface, 1, buffer_id);
  wl_resource_set_implementation (buffer_resource, &dma_buf_buffer_impl,
                                  dma_buf, NULL);
  buffer = meta_wayland_buffer_from_resource (dma_buf->manager->compositor,
                                              buffer_resource);

  meta_wayland_buffer_realize (buffer);
  if (!meta_wayland_dma_buf_realize_texture (buffer, &error))
    {
      /* EGL import failed. Blobs without YUV import support reject
       * every YUV format, but the buffer is still fully usable for
       * direct scanout, which imports through gbm and never touches
       * EGL. Keep dma-buf buffers alive textureless: a fullscreen
       * opaque surface (the gst waylandsink architecture: opaque
       * black toplevel + video subsurface) is then scanned out
       * directly - zero copy. */
      if (buffer->type != META_WAYLAND_BUFFER_TYPE_DMA_BUF)
        {
          if (buffer_id == 0)
            {
              zwp_linux_buffer_params_v1_send_failed (params_resource);
            }
          else
            {
              wl_resource_post_error (params_resource,
                                      ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                      "failed to import supplied dmabufs: %s",
                                      error ? error->message : "unknown error");
            }

          /* will unref the MetaWaylandBuffer */
          wl_resource_destroy (buffer->resource);
          return;
        }

      g_warning_once ("dma-buf: EGL import failed; keeping buffer "
                      "textureless for direct scanout");
      g_clear_error (&error);
    }

    /* If buffer_id is 0, we are using the non-immediate interface, so
     * need to send a success event with our buffer. */
    if (buffer_id == 0)
      zwp_linux_buffer_params_v1_send_created (params_resource,
                                               buffer->resource);
}

static void
buffer_params_create (struct wl_client   *client,
                      struct wl_resource *params_resource,
                      int32_t             width,
                      int32_t             height,
                      uint32_t            format,
                      uint32_t            flags)
{
  buffer_params_create_common (client, params_resource, 0, width, height,
                               format, flags);
}

static void
buffer_params_create_immed (struct wl_client   *client,
                            struct wl_resource *params_resource,
                            uint32_t            buffer_id,
                            int32_t             width,
                            int32_t             height,
                            uint32_t            format,
                            uint32_t            flags)
{
  buffer_params_create_common (client, params_resource, buffer_id, width,
                               height, format, flags);
}

static const struct zwp_linux_buffer_params_v1_interface buffer_params_implementation =
{
  buffer_params_destroy,
  buffer_params_add,
  buffer_params_create,
  buffer_params_create_immed,
};

static void
dma_buf_handle_destroy (struct wl_client   *client,
                        struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
dma_buf_handle_create_buffer_params (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            params_id)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    wl_resource_get_user_data (dma_buf_resource);
  struct wl_resource *params_resource;
  MetaWaylandDmaBufBuffer *dma_buf;

  dma_buf = g_object_new (META_TYPE_WAYLAND_DMA_BUF_BUFFER, NULL);
  dma_buf->manager = dma_buf_manager;

  params_resource =
    wl_resource_create (client,
                        &zwp_linux_buffer_params_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        params_id);
  wl_resource_set_implementation (params_resource,
                                  &buffer_params_implementation,
                                  dma_buf,
                                  buffer_params_destructor);
}

static void
feedback_destroy (struct wl_client   *client,
                  struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_implementation =
{
  feedback_destroy,
};

static void
feedback_destructor (struct wl_resource *resource)
{
}

static void
dma_buf_handle_get_default_feedback (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            feedback_id)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    wl_resource_get_user_data (dma_buf_resource);
  struct wl_resource *feedback_resource;

  feedback_resource =
    wl_resource_create (client,
                        &zwp_linux_dmabuf_feedback_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        feedback_id);

  wl_resource_set_implementation (feedback_resource,
                                  &feedback_implementation,
                                  NULL,
                                  feedback_destructor);

  meta_wayland_dma_buf_feedback_send_format_table (dma_buf_manager->default_feedback,
                                                   dma_buf_manager,
                                                   feedback_resource);
  meta_wayland_dma_buf_feedback_send (dma_buf_manager->default_feedback,
                                      dma_buf_manager,
                                      feedback_resource);
}

#ifdef HAVE_NATIVE_BACKEND
static int
find_scanout_tranche_func (gconstpointer a,
                           gconstpointer b)
{
  const MetaWaylandDmaBufTranche *tranche = a;

  if (tranche->scanout_crtc_id)
    return 0;
  else
    return -1;
}

static void
ensure_scanout_tranche (MetaWaylandDmaBufSurfaceFeedback *surface_feedback,
                        MetaCrtc                         *crtc)
{
  MetaWaylandDmaBufManager *dma_buf_manager = surface_feedback->dma_buf_manager;
  MetaContext *context =
    meta_wayland_compositor_get_context (dma_buf_manager->compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaWaylandDmaBufFeedback *feedback = surface_feedback->feedback;
  MetaCrtcKms *crtc_kms;
  MetaKmsPlane *kms_plane;
  MetaWaylandDmaBufTranche *tranche;
  GList *el;
  int i;
  g_autoptr (GArray) formats = NULL;
  MetaWaylandDmaBufTranchePriority priority;
  MetaWaylandDmaBufTrancheFlags flags;

  g_return_if_fail (META_IS_CRTC_KMS (crtc));

  crtc_kms = META_CRTC_KMS (crtc);
  kms_plane = meta_crtc_kms_get_assigned_primary_plane (crtc_kms);

  g_return_if_fail (META_IS_KMS_PLANE (kms_plane));

  el = g_list_find_custom (feedback->tranches, NULL, find_scanout_tranche_func);
  if (el)
    {
      tranche = el->data;

      if (tranche->scanout_crtc_id == meta_crtc_get_id (crtc))
        return;

      meta_wayland_dma_buf_tranche_free (tranche);
      feedback->tranches = g_list_delete_link (feedback->tranches, el);
    }

  formats = g_array_new (FALSE, FALSE, sizeof (MetaWaylandDmaBufFormat));
  if (should_send_modifiers_scanout_tranches (backend))
    {
      for (i = 0; i < dma_buf_manager->formats->len; i++)
        {
          MetaWaylandDmaBufFormat format =
            g_array_index (dma_buf_manager->formats,
                           MetaWaylandDmaBufFormat,
                           i);

          if (format.drm_modifier == DRM_FORMAT_MOD_INVALID)
            continue;

          if (!crtc_supports_modifier (crtc_kms,
                                       format.drm_format,
                                       format.drm_modifier))
            {
              const MetaFormatInfo *format_info;

              format_info = meta_format_info_from_drm_format (format.drm_format);
              if (!format_info)
                {
                  /* exotic scanout formats have no opaque substitute */
                  continue;
                }

              if (format_info->opaque_substitute == DRM_FORMAT_INVALID ||
                  !crtc_supports_modifier (crtc_kms,
                                           format_info->opaque_substitute,
                                           format.drm_modifier))
                continue;
            }

          g_array_append_val (formats, format);
        }

      if (formats->len == 0)
        return;
    }
  else
    {
      for (i = 0; i < dma_buf_manager->formats->len; i++)
        {
          MetaWaylandDmaBufFormat format =
            g_array_index (dma_buf_manager->formats,
                           MetaWaylandDmaBufFormat,
                           i);

          if (format.drm_modifier != DRM_FORMAT_MOD_INVALID)
            continue;

          if (!meta_kms_plane_is_format_supported (kms_plane, format.drm_format))
            continue;

          g_array_append_val (formats, format);
        }

      if (formats->len == 0)
        return;
    }

  priority = META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_HIGH;
  flags = META_WAYLAND_DMA_BUF_TRANCHE_FLAG_SCANOUT;
  tranche = meta_wayland_dma_buf_tranche_new (feedback->main_device_id,
                                              formats,
                                              priority,
                                              flags);
  tranche->scanout_crtc_id = meta_crtc_get_id (crtc);
  meta_wayland_dma_buf_feedback_add_tranche (feedback, tranche);
}

static void
clear_scanout_tranche (MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
  MetaWaylandDmaBufFeedback *feedback = surface_feedback->feedback;
  MetaWaylandDmaBufTranche *tranche;
  GList *el;

  el = g_list_find_custom (feedback->tranches, NULL, find_scanout_tranche_func);
  if (!el)
    return;

  tranche = el->data;
  meta_wayland_dma_buf_tranche_free (tranche);
  feedback->tranches = g_list_delete_link (feedback->tranches, el);
}
#endif /* HAVE_NATIVE_BACKEND */

static void
update_surface_feedback_tranches (MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
#ifdef HAVE_NATIVE_BACKEND
  MetaCrtc *crtc;

  crtc = meta_wayland_surface_get_scanout_candidate (surface_feedback->surface);
  if (crtc)
    ensure_scanout_tranche (surface_feedback, crtc);
  else
    clear_scanout_tranche (surface_feedback);
#endif /* HAVE_NATIVE_BACKEND */
}

static void
on_scanout_candidate_changed (MetaWaylandSurface               *surface,
                              GParamSpec                       *pspec,
                              MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
  GList *l;

  update_surface_feedback_tranches (surface_feedback);

  for (l = surface_feedback->resources; l; l = l->next)
    {
      struct wl_resource *resource = l->data;

      meta_wayland_dma_buf_feedback_send (surface_feedback->feedback,
                                          surface_feedback->dma_buf_manager,
                                          resource);
    }
}

static void
surface_feedback_surface_destroyed_cb (gpointer user_data)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback = user_data;

  g_list_foreach (surface_feedback->resources,
                  (GFunc) wl_resource_set_user_data,
                  NULL);
  g_list_free (surface_feedback->resources);

  meta_wayland_dma_buf_feedback_free (surface_feedback->feedback);

  g_free (surface_feedback);
}

static MetaWaylandDmaBufSurfaceFeedback *
ensure_surface_feedback (MetaWaylandDmaBufManager *dma_buf_manager,
                         MetaWaylandSurface       *surface)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;

  surface_feedback = g_object_get_qdata (G_OBJECT (surface),
                                         quark_dma_buf_surface_feedback);
  if (surface_feedback)
    return surface_feedback;

  surface_feedback = g_new0 (MetaWaylandDmaBufSurfaceFeedback, 1);
  surface_feedback->dma_buf_manager = dma_buf_manager;
  surface_feedback->surface = surface;
  surface_feedback->feedback =
    meta_wayland_dma_buf_feedback_copy (dma_buf_manager->default_feedback);

  surface_feedback->scanout_candidate_changed_id =
    g_signal_connect (surface, "notify::scanout-candidate",
                      G_CALLBACK (on_scanout_candidate_changed),
                      surface_feedback);

  g_object_set_qdata_full (G_OBJECT (surface),
                           quark_dma_buf_surface_feedback,
                           surface_feedback,
                           surface_feedback_surface_destroyed_cb);

  return surface_feedback;
}

static void
surface_feedback_destructor (struct wl_resource *resource)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;

  surface_feedback = wl_resource_get_user_data (resource);
  if (!surface_feedback)
    return;

  surface_feedback->resources = g_list_remove (surface_feedback->resources,
                                               resource);
  if (!surface_feedback->resources)
    {
      g_clear_signal_handler (&surface_feedback->scanout_candidate_changed_id,
                              surface_feedback->surface);
      g_object_set_qdata (G_OBJECT (surface_feedback->surface),
                          quark_dma_buf_surface_feedback, NULL);
    }
}

static void
dma_buf_handle_get_surface_feedback (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            feedback_id,
                                     struct wl_resource *surface_resource)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    wl_resource_get_user_data (dma_buf_resource);
  MetaWaylandSurface *surface =
    wl_resource_get_user_data (surface_resource);
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;
  struct wl_resource *feedback_resource;

  surface_feedback = ensure_surface_feedback (dma_buf_manager, surface);

  feedback_resource =
    wl_resource_create (client,
                        &zwp_linux_dmabuf_feedback_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        feedback_id);

  wl_resource_set_implementation (feedback_resource,
                                  &feedback_implementation,
                                  surface_feedback,
                                  surface_feedback_destructor);
  surface_feedback->resources = g_list_prepend (surface_feedback->resources,
                                                feedback_resource);

  meta_wayland_dma_buf_feedback_send_format_table (surface_feedback->feedback,
                                                   dma_buf_manager,
                                                   feedback_resource);
  meta_wayland_dma_buf_feedback_send (surface_feedback->feedback,
                                      dma_buf_manager,
                                      feedback_resource);
}

static const struct zwp_linux_dmabuf_v1_interface dma_buf_implementation =
{
  dma_buf_handle_destroy,
  dma_buf_handle_create_buffer_params,
  dma_buf_handle_get_default_feedback,
  dma_buf_handle_get_surface_feedback,
};

static void
send_modifiers (struct wl_resource      *resource,
                MetaWaylandDmaBufFormat *format,
                GHashTable              *sent_formats)
{
  g_assert (wl_resource_get_version (resource) <
            ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION);

  /* v3 has no scanout tranches; scanout-only pairs would advertise a
   * renderability contract the compositor cannot keep. */
  if (format->scanout_only)
    return;

  if (!g_hash_table_contains (sent_formats,
                              GUINT_TO_POINTER (format->drm_format)))
    {
      g_hash_table_add (sent_formats, GUINT_TO_POINTER (format->drm_format));
      zwp_linux_dmabuf_v1_send_format (resource, format->drm_format);
    }

  if (wl_resource_get_version (resource) <
      ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
    return;

  zwp_linux_dmabuf_v1_send_modifier (resource,
                                     format->drm_format,
                                     format->drm_modifier >> 32,
                                     format->drm_modifier & 0xffffffff);
}

static void
dma_buf_bind (struct wl_client *client,
              void             *user_data,
              uint32_t          version,
              uint32_t          id)
{
  MetaWaylandDmaBufManager *dma_buf_manager = user_data;
  struct wl_resource *resource;

  resource = wl_resource_create (client, &zwp_linux_dmabuf_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource, &dma_buf_implementation,
                                  dma_buf_manager, NULL);

  if (version < ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
    {
      g_autoptr (GHashTable) sent_formats = NULL;
      unsigned int i;

      sent_formats = g_hash_table_new (NULL, NULL);

      for (i = 0; i < dma_buf_manager->formats->len; i++)
        {
          MetaWaylandDmaBufFormat *format =
            &g_array_index (dma_buf_manager->formats,
                            MetaWaylandDmaBufFormat,
                            i);

          send_modifiers (resource, format, sent_formats);
        }
    }
}

static void
add_format (MetaWaylandDmaBufManager *dma_buf_manager,
            EGLDisplay                egl_display,
            uint32_t                  drm_format)
{
  MetaContext *context = dma_buf_manager->compositor->context;
  MetaBackend *backend = meta_context_get_backend (context);
  MetaEgl *egl = meta_backend_get_egl (backend);
  EGLint num_modifiers;
  g_autofree EGLuint64KHR *modifiers = NULL;
  g_autoptr (GError) error = NULL;
  int i;
  MetaWaylandDmaBufFormat format;

  if (!should_send_modifiers (backend))
    goto add_fallback;

  /* First query the number of available modifiers, then allocate an array,
   * then fill the array. */
  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format, 0, NULL,
                                         NULL, &num_modifiers, NULL))
    goto add_fallback;

  if (num_modifiers == 0)
    goto add_fallback;

  modifiers = g_new0 (uint64_t, num_modifiers);
  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format,
                                         num_modifiers, modifiers, NULL,
                                         &num_modifiers, &error))
    {
      g_warning ("Failed to query modifiers for format 0x%" PRIu32 ": %s",
                 drm_format, error->message);
      goto add_fallback;
    }

  for (i = 0; i < num_modifiers; i++)
    {
      format = (MetaWaylandDmaBufFormat) {
        .drm_format = drm_format,
        .drm_modifier = modifiers[i],
        .table_index = dma_buf_manager->formats->len,
      };
      g_array_append_val (dma_buf_manager->formats, format);
    }

add_fallback:
  format = (MetaWaylandDmaBufFormat) {
    .drm_format = drm_format,
    .drm_modifier = DRM_FORMAT_MOD_INVALID,
    .table_index = dma_buf_manager->formats->len,
  };
  g_array_append_val (dma_buf_manager->formats, format);
}

/*
 * This is the structure the data is expected to have in the shared memory file
 * shared with clients, according to the Wayland Linux DMA buffer protocol.
 * It's structured as 16 bytes (128 bits) per entry, where each entry consists
 * of the following:
 *
 * [ 32 bit format  ][ 32 bit padding ][          64 bit modifier         ]
 */
typedef struct _MetaWaylandDmaBufFormatEntry
{
  uint32_t drm_format;
  uint32_t unused_padding;
  uint64_t drm_modifier;
} MetaWaylandDmaBufFormatEntry;

G_STATIC_ASSERT (sizeof (MetaWaylandDmaBufFormatEntry) == 16);
G_STATIC_ASSERT (offsetof (MetaWaylandDmaBufFormatEntry, drm_format) == 0);
G_STATIC_ASSERT (offsetof (MetaWaylandDmaBufFormatEntry, drm_modifier) == 8);

static void
init_format_table (MetaWaylandDmaBufManager *dma_buf_manager)
{
  g_autofree MetaWaylandDmaBufFormatEntry *format_table = NULL;
  size_t size;
  int i;

  size = sizeof (MetaWaylandDmaBufFormatEntry) * dma_buf_manager->formats->len;
  format_table = g_malloc0 (size);

  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (dma_buf_manager->formats, MetaWaylandDmaBufFormat, i);

      format_table[i].drm_format = format->drm_format;
      format_table[i].drm_modifier = format->drm_modifier;
    }

  dma_buf_manager->format_table_file =
    meta_anonymous_file_new (size, (uint8_t *) format_table);
}

/* Probe whether the EGL implementation can actually import the given
 * drm format: allocate a small linear gbm buffer and run a canonical
 * EGL_LINUX_DMA_BUF_EXT import on it. Some blobs advertise YUV
 * formats through eglQueryDmaBufFormatsEXT while their import path
 * rejects every YUV format with EGL_BAD_PARAMETER; advertising those
 * turns clients' immediate imports into fatal protocol errors.
 * Formats the allocator cannot provide stay advertised (unknown
 * capability, not a proven failure). */
static gboolean
dmabuf_format_import_probe (MetaEgl           *egl,
                            EGLDisplay         egl_display,
                            struct gbm_device *gbm,
                            uint32_t           format)
{
  struct gbm_bo *bo;
  EGLImageKHR egl_image;
  EGLint attribs[32];
  int probe_fds[2] = { -1, -1 };
  uint64_t modifier;
  gboolean use_modifier;
  int fd, plane_count, i;
  gboolean ok = FALSE;

  bo = gbm_bo_create (gbm, 64, 64, format, GBM_BO_USE_LINEAR);
  if (!bo)
    {
      g_message ("[dmabuf-probe] %.4s: kept (gbm alloc unsupported)",
                 (char *) &format);
      return TRUE;
    }

  modifier = gbm_bo_get_modifier (bo);
  /* Same rule as MODIFIER_IS_VALID in meta_egl.c: LINEAR and
   * DRM_FORMAT_MOD_INVALID must be omitted, not sent as attributes. */
  use_modifier = modifier != DRM_FORMAT_MOD_INVALID &&
                 modifier != DRM_FORMAT_MOD_LINEAR;
  fd = gbm_bo_get_fd (bo);
  if (fd < 0)
    {
      gbm_bo_destroy (bo);
      return TRUE;
    }

  i = 0;
  attribs[i++] = EGL_WIDTH;
  attribs[i++] = 64;
  attribs[i++] = EGL_HEIGHT;
  attribs[i++] = 64;
  attribs[i++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[i++] = format;
  for (plane_count = 0; plane_count < 2; plane_count++)
    {
      if (plane_count >= gbm_bo_get_plane_count (bo))
        break;
      probe_fds[plane_count] =
        plane_count == 0 ? fd : gbm_bo_get_fd_for_plane (bo, plane_count);
      if (probe_fds[plane_count] < 0)
        {
          /* Per-plane export unsupported: capability unknown, keep
           * the format rather than import-test it with fd -1. */
          g_message ("[dmabuf-probe] %.4s: kept (plane %d fd export "
                     "unsupported)", (char *) &format, plane_count);
          if (probe_fds[1] >= 0 && probe_fds[1] != probe_fds[0])
            close (probe_fds[1]);
          close (fd);
          gbm_bo_destroy (bo);
          return TRUE;
        }
      /* FD/OFFSET/PITCH are a stride-3 enum family
       * (PLANE0_FD=0x3272 .. PLANE1_FD=0x3275). */
      attribs[i++] = EGL_DMA_BUF_PLANE0_FD_EXT + 3 * plane_count;
      attribs[i++] = probe_fds[plane_count];
      attribs[i++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT + 3 * plane_count;
      attribs[i++] = gbm_bo_get_offset (bo, plane_count);
      attribs[i++] = EGL_DMA_BUF_PLANE0_PITCH_EXT + 3 * plane_count;
      attribs[i++] = gbm_bo_get_stride_for_plane (bo, plane_count);
      if (use_modifier)
        {
          /* MODIFIER_LO/HI are stride-2 enum blocks (0x3443..0x3446),
           * unlike the stride-3 FD/OFFSET/PITCH block above. */
          attribs[i++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2 * plane_count;
          attribs[i++] = (EGLint) (modifier & 0xFFFFFFFFu);
          attribs[i++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2 * plane_count;
          attribs[i++] = (EGLint) (modifier >> 32);
        }
    }
  /* YUV hints are sent for RGB probes too: empirically tolerated by
   * this blob (verified EGL_SUCCESS on XRGB8888) and the spec treats
   * them as undefined-for-RGB rather than an error. */
  attribs[i++] = EGL_YUV_COLOR_SPACE_HINT_EXT;
  attribs[i++] = EGL_ITU_REC601_EXT;
  attribs[i++] = EGL_SAMPLE_RANGE_HINT_EXT;
  attribs[i++] = EGL_YUV_NARROW_RANGE_EXT;
  attribs[i++] = EGL_NONE;

  egl_image = meta_egl_create_image (egl, egl_display, EGL_NO_CONTEXT,
                                     EGL_LINUX_DMA_BUF_EXT,
                                     (EGLClientBuffer) NULL, attribs,
                                     NULL);
  ok = egl_image != EGL_NO_IMAGE_KHR;
  g_message ("[dmabuf-probe] %.4s: %s", (char *) &format,
             ok ? "import ok" : "import REJECTED - dropped");
  if (ok)
    meta_egl_destroy_image (egl, egl_display, egl_image, NULL);

  for (plane_count = 1; plane_count < 2; plane_count++)
    {
      if (probe_fds[plane_count] >= 0 &&
          probe_fds[plane_count] != probe_fds[0])
        close (probe_fds[plane_count]);
    }
  close (fd);
  gbm_bo_destroy (bo);

  return ok;
}

static void
filter_formats_by_import_capability (MetaWaylandDmaBufManager  *dma_buf_manager,
                                     MetaEgl                   *egl,
                                     EGLDisplay                 egl_display,
                                     const char                *device_path)
{
  GArray *formats = dma_buf_manager->formats;
  struct gbm_device *gbm;
  int fd;
  guint i;

  /* Some EGL stacks (this blob) do not resolve eglQueryDisplayAttribEXT,
   * leaving device_path NULL; fall back to the first KMS GPU. */
  if (!device_path)
    {
      GList *gpus = meta_backend_get_gpus (meta_context_get_backend (
          meta_wayland_compositor_get_context (dma_buf_manager->compositor)));

      if (gpus)
        device_path = meta_gpu_kms_get_file_path (META_GPU_KMS (gpus->data));
    }

  if (!device_path)
    {
      g_warning ("dmabuf: no DRM device file, skipping import probe");
      return;
    }

  fd = open (device_path, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return;

  gbm = gbm_create_device (fd);
  if (!gbm)
    {
      close (fd);
      return;
    }

  GHashTable *scanout_formats;
  uint32_t fi;

  /* Formats the display hardware can scan out survive the probe even
   * when EGL import fails: direct scanout reaches the plane through
   * gbm/drm handles and never touches the GL import path. Dropping
   * them here would keep clients from ever negotiating 10-bit or
   * other scanout-only routes. The plane resources live on the KMS
   * (card) device; the probe fd may be a render node, where the
   * enumeration returns nothing. */
  scanout_formats = g_hash_table_new (g_direct_hash, g_direct_equal);
#ifdef HAVE_NATIVE_BACKEND
  {
    MetaContext *context =
      meta_wayland_compositor_get_context (dma_buf_manager->compositor);
    MetaBackend *backend = meta_context_get_backend (context);
    MetaRenderer *renderer = meta_backend_get_renderer (backend);
    GList *l;

    for (l = meta_renderer_get_views (renderer); l; l = l->next)
      {
        MetaCrtc *crtc = meta_renderer_view_get_crtc (META_RENDERER_VIEW (l->data));
        MetaCrtcKms *crtc_kms;
        MetaKmsPlane *kms_plane;
        GArray *plane_formats;

        if (!crtc || !META_IS_CRTC_KMS (crtc))
          continue;
        crtc_kms = META_CRTC_KMS (crtc);
        kms_plane = meta_crtc_kms_get_assigned_primary_plane (crtc_kms);
        if (!kms_plane)
          continue;
        plane_formats = meta_kms_plane_copy_drm_format_list (kms_plane);
        for (fi = 0; fi < plane_formats->len; fi++)
          g_hash_table_add (scanout_formats,
                            GUINT_TO_POINTER (g_array_index (plane_formats,
                                                             uint32_t, fi)));
        g_array_unref (plane_formats);
      }
  }
#endif

  for (i = 0; i < formats->len;)
    {
      MetaWaylandDmaBufFormat *fmt =
        &g_array_index (formats, MetaWaylandDmaBufFormat, i);

      if (!dmabuf_format_import_probe (egl, egl_display, gbm,
                                       fmt->drm_format) &&
          !g_hash_table_contains (scanout_formats,
                                  GUINT_TO_POINTER (fmt->drm_format)))
        {
          g_array_remove_index (formats, i);
          continue;
        }
      i++;
    }

  /* Scanout-capable formats missing from the EGL-derived table get
   * (format, modifier) pairs appended from the CRTC primary planes'
   * modifier tables: the planes display them directly and DMA_DRM
   * clients cannot negotiate pairs that are not advertised. MPP
   * delivers 10-bit NV15/NV20 and AFBC variants only through these
   * pairs (weston advertises the same IN_FORMATS table, which is why
   * they work there). */
  {
    MetaContext *context =
      meta_wayland_compositor_get_context (dma_buf_manager->compositor);
    MetaBackend *backend = meta_context_get_backend (context);
    MetaRenderer *renderer = meta_backend_get_renderer (backend);
    GHashTableIter iter;
    gpointer key, value;
    GList *l;
    gboolean added = FALSE;

    g_hash_table_iter_init (&iter, scanout_formats);
    while (g_hash_table_iter_next (&iter, &key, &value))
      {
        uint32_t drm_format = GPOINTER_TO_UINT (key);
        gboolean present = FALSE;
        int j;

        for (j = 0; j < formats->len; j++)
          {
            MetaWaylandDmaBufFormat *e =
              &g_array_index (formats, MetaWaylandDmaBufFormat, j);
            if (e->drm_format == drm_format)
              {
                present = TRUE;
                break;
              }
          }
        if (present)
          continue;

#ifdef HAVE_NATIVE_BACKEND
        for (l = meta_renderer_get_views (renderer); l; l = l->next)
          {
            MetaCrtc *crtc =
              meta_renderer_view_get_crtc (META_RENDERER_VIEW (l->data));
            MetaCrtcKms *crtc_kms;
            MetaKmsPlane *kms_plane;
            GArray *modifiers;
            int mi;

            if (!crtc || !META_IS_CRTC_KMS (crtc))
              continue;
            crtc_kms = META_CRTC_KMS (crtc);
            kms_plane = meta_crtc_kms_get_assigned_primary_plane (crtc_kms);
            if (!kms_plane)
              continue;

            modifiers =
              meta_kms_plane_get_modifiers_for_format (kms_plane, drm_format);
            if (!modifiers)
              continue;
            for (mi = 0; mi < modifiers->len; mi++)
              {
                MetaWaylandDmaBufFormat entry;
                uint64_t modifier =
                  g_array_index (modifiers, uint64_t, mi);
                int k;

                /* dedup against entries already appended for this
                 * format by an earlier view */
                for (k = formats->len; k > 0; )
                  {
                    MetaWaylandDmaBufFormat *e =
                      &g_array_index (formats, MetaWaylandDmaBufFormat,
                                      k - 1);
                    if (e->drm_format != drm_format)
                      break;
                    if (e->drm_modifier == modifier)
                      break;
                    k--;
                  }
                if (k > 0 && formats->len > 0)
                  {
                    gboolean dup = FALSE;
                    for (j = formats->len; j > 0; j--)
                      {
                        MetaWaylandDmaBufFormat *e =
                          &g_array_index (formats, MetaWaylandDmaBufFormat,
                                          j - 1);
                        if (e->drm_format != drm_format)
                          break;
                        if (e->drm_modifier == modifier)
                          {
                            dup = TRUE;
                            break;
                          }
                      }
                    if (dup)
                      continue;
                  }

                entry.drm_format = drm_format;
                entry.drm_modifier = modifier;
                /* Formats without a format-info entry (NV16/NV20)
                 * cannot be GL-realized; restrict them to scanout
                 * tranches. */
                entry.scanout_only =
                  meta_format_info_from_drm_format (drm_format) == NULL;
                g_array_append_val (formats, entry);
                added = TRUE;
              }
          }
#endif
      }
    if (added)
      g_message ("dmabuf: appended KMS (format, modifier) pairs for "
                 "scanout-only formats");
  }

  g_hash_table_destroy (scanout_formats);

  /* Mali AFBC pseudo-format pairs, matching the Rockchip GStreamer
   * producer's DMA_DRM offer: mppvideodec tags compressed output
   * YU08/YU10/NV20/YUYV with ARM AFBC, and waylandsink negotiates on
   * exact (fourcc, modifier) pairs, so without these the decoder's
   * compressed output cannot link at all. They import through GL (the
   * Mali texture unit decompresses AFBC). The RK3588 VOP2 lists
   * YU08/YU10 for its AFBC windows only ("non-Linear mode only" in
   * rockchip_vop2_reg.c); whether the CRTC primary plane exposes them
   * is device state, and the scanout appends above already follow
   * whatever the primary plane advertises.
   *
   * The modifier set is queried from the GPU driver at runtime, never
   * hardcoded: the AFBC superblock geometry is per-SoC (16x16 on
   * RK3588, 32x8 on RK3572) and the blob already reports what it can
   * import. An empty answer means the GPU imports no AFBC for the
   * format and nothing is advertised (linear offers keep working). */
  {
    MetaContext *afbc_context =
      meta_wayland_compositor_get_context (dma_buf_manager->compositor);
    MetaBackend *afbc_backend = meta_context_get_backend (afbc_context);
    MetaEgl *egl = meta_backend_get_egl (afbc_backend);
    ClutterBackend *clutter_backend =
      meta_backend_get_clutter_backend (afbc_backend);
    CoglContext *cogl_context =
      clutter_backend_get_cogl_context (clutter_backend);
    EGLDisplay egl_display = cogl_context_get_egl_display (cogl_context);
    /* NV20 is deliberately absent: the blob has no NV20 support at
     * all (neither the format table nor AFBC), so advertising it
     * would negotiate 4:2:2 AFBC streams into unimportable buffers;
     * without the pair the producer's remaining NV20 offer is its
     * RFBC (64x4) compressed pair. */
    /* YUYV is deliberately absent like NV20: its multi-texture route
     * is per-plane GR88 (rejected by the blob) and the ext-OES
     * fallback only covers NV12, so an advertised YUYV pair would
     * negotiate into an undisplayable buffer. */
    static const uint32_t afbc_formats[] = {
      DRM_FORMAT_YUV420_8BIT,
      DRM_FORMAT_YUV420_10BIT,
    };
    size_t afi;

    for (afi = 0; afi < G_N_ELEMENTS (afbc_formats); afi++)
      {
        EGLuint64KHR modifiers[64];
        EGLint num_modifiers = 0;
        gboolean added = FALSE;
        int mi;

        if (!meta_egl_query_dma_buf_modifiers (egl, egl_display,
                                               afbc_formats[afi],
                                               G_N_ELEMENTS (modifiers),
                                               modifiers, NULL,
                                               &num_modifiers, NULL) ||
            num_modifiers <= 0)
          {
            g_message ("dmabuf: no GPU AFBC modifier advertised for "
                       "%.4s; keeping the format out",
                       (char *) &afbc_formats[afi]);
            continue;
          }

        for (mi = 0; mi < num_modifiers; mi++)
          {
            MetaWaylandDmaBufFormat entry;
            uint64_t modifier = modifiers[mi];
            gboolean dup;
            int k;

            if (modifier == DRM_FORMAT_MOD_INVALID ||
                modifier == DRM_FORMAT_MOD_LINEAR ||
                !fourcc_mod_is_vendor (modifier, ARM))
              continue;

            /* Dedup against pairs the earlier segments (EGL-derived
             * table, KMS scanout appends) may already carry. */
            dup = FALSE;
            for (k = formats->len; k > 0; k--)
              {
                MetaWaylandDmaBufFormat *e =
                  &g_array_index (formats, MetaWaylandDmaBufFormat, k - 1);
                if (e->drm_format != afbc_formats[afi])
                  break;
                if (e->drm_modifier == modifier)
                  {
                    dup = TRUE;
                    break;
                  }
              }
            if (dup)
              continue;

            entry.drm_format = afbc_formats[afi];
            entry.drm_modifier = modifier;
            /* AFBC pairs import through GL; whether the primary
             * plane also scans them out is device state, the KMS
             * appends above own that tranche. */
            entry.scanout_only = FALSE;
            g_array_append_val (formats, entry);
            added = TRUE;
          }

        if (added)
          g_message ("dmabuf: advertised Mali AFBC pseudo-format pairs "
                     "for %.4s from the GPU modifier query",
                     (char *) &afbc_formats[afi]);
      }
  }
  gbm_device_destroy (gbm);
  close (fd);

  if (formats->len == 0)
    g_warning ("dmabuf: no advertised format passed the import probe");

  /* Compact the table: every surviving entry must carry its new index,
   * the feedback paths send these indices to clients verbatim. */
  for (i = 0; i < formats->len; i++)
    g_array_index (formats, MetaWaylandDmaBufFormat, i).table_index = i;
}

static gboolean
init_formats (MetaWaylandDmaBufManager  *dma_buf_manager,
              EGLDisplay                 egl_display,
              const char                *device_path,
              GError                   **error)
{
  MetaContext *context = dma_buf_manager->compositor->context;
  MetaBackend *backend = meta_context_get_backend (context);
  MetaEgl *egl = meta_backend_get_egl (backend);
  EGLint num_formats;
  g_autofree EGLint *driver_formats = NULL;
  int i;
  const MetaFormatInfo *format_info;

  dma_buf_manager->formats = g_array_new (FALSE, FALSE,
                                          sizeof (MetaWaylandDmaBufFormat));

  if (!meta_egl_query_dma_buf_formats (egl, egl_display, 0, NULL, &num_formats,
                                       error))
    return FALSE;

  if (num_formats == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "EGL doesn't support any DRM formats");
      return FALSE;
    }

  driver_formats = g_new0 (EGLint, num_formats);
  if (!meta_egl_query_dma_buf_formats (egl, egl_display, num_formats,
                                       driver_formats, &num_formats, error))
    return FALSE;

  for (i = 0; i < num_formats; i++)
    {
      format_info = meta_format_info_from_drm_format (driver_formats[i]);
      if (format_info && format_info->multi_texture_format !=
          META_MULTI_TEXTURE_FORMAT_INVALID)
        add_format (dma_buf_manager, egl_display, driver_formats[i]);
    }

  if (dma_buf_manager->formats->len == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "EGL doesn't support any DRM formats supported by the "
                   "compositor");
      return FALSE;
    }

  filter_formats_by_import_capability (dma_buf_manager, egl, egl_display,
                                       device_path);

  init_format_table (dma_buf_manager);
  return TRUE;
}

static void
init_default_feedback (MetaWaylandDmaBufManager *dma_buf_manager)
{
  MetaWaylandDmaBufTranchePriority priority;
  MetaWaylandDmaBufTrancheFlags flags;
  MetaWaylandDmaBufTranche *tranche;

  GArray *render_formats;
  guint i;

  dma_buf_manager->default_feedback =
    meta_wayland_dma_buf_feedback_new (dma_buf_manager->main_device_id);

  /* The default tranche is the renderability contract; scanout-only
   * formats belong to the scanout tranche exclusively. */
  render_formats =
    g_array_new (FALSE, FALSE, sizeof (MetaWaylandDmaBufFormat));
  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat f =
        g_array_index (dma_buf_manager->formats, MetaWaylandDmaBufFormat, i);

      if (f.scanout_only)
        continue;
      g_array_append_val (render_formats, f);
    }

  priority = META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_DEFAULT;
  flags = META_WAYLAND_DMA_BUF_TRANCHE_FLAG_NONE;
  tranche = meta_wayland_dma_buf_tranche_new (dma_buf_manager->main_device_id,
                                              render_formats,
                                              priority,
                                              flags);
  g_array_unref (render_formats);
  meta_wayland_dma_buf_feedback_add_tranche (dma_buf_manager->default_feedback,
                                             tranche);
}

/**
 * meta_wayland_dma_buf_manager_new:
 * @compositor: The #MetaWaylandCompositor
 *
 * Creates the global Wayland object that exposes the linux-dmabuf protocol.
 *
 * Returns: (transfer full): The MetaWaylandDmaBufManager instance.
 */
MetaWaylandDmaBufManager *
meta_wayland_dma_buf_manager_new (MetaWaylandCompositor  *compositor,
                                  GError                **error)
{
  MetaContext *context =
    meta_wayland_compositor_get_context (compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_context_get_egl_display (cogl_context);
  dev_t device_id = 0;
  int protocol_version;
  EGLDeviceEXT egl_device;
  EGLAttrib attrib;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (MetaWaylandDmaBufManager) dma_buf_manager = NULL;
  const char *device_path = NULL;
  struct stat device_stat;

  g_assert (backend && egl && clutter_backend && cogl_context && egl_display);

  if (!meta_egl_has_extensions (egl, egl_display, NULL,
                                "EGL_EXT_image_dma_buf_import_modifiers",
                                NULL))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "Missing 'EGL_EXT_image_dma_buf_import_modifiers'");
      return NULL;
    }

  if (!meta_egl_query_display_attrib (egl, egl_display,
                                      EGL_DEVICE_EXT, &attrib,
                                      &local_error))
    {
      g_warning ("Failed to query EGL device from primary EGL display: %s",
                 local_error->message);
      protocol_version = 3;
      goto initialize;
    }
  egl_device = (EGLDeviceEXT) attrib;

  if (meta_egl_egl_device_has_extensions (egl, egl_device, NULL,
                                          "EGL_EXT_device_drm_render_node",
                                          NULL))
    {
      if (!meta_egl_query_device_string (egl, egl_device,
                                         EGL_DRM_RENDER_NODE_FILE_EXT,
                                         &device_path, &local_error))
        {
          g_warning ("Failed to query EGL render node path: %s",
                     local_error->message);
          g_clear_error (&local_error);
        }
    }

  if (!device_path &&
      meta_egl_egl_device_has_extensions (egl, egl_device, NULL,
                                          "EGL_EXT_device_drm",
                                          NULL))
    {
      if (!meta_egl_query_device_string (egl, egl_device,
                                         EGL_DRM_DEVICE_FILE_EXT,
                                         &device_path, &local_error))
        {
          g_warning ("Failed to query EGL render node path: %s",
                     local_error->message);
          g_clear_error (&local_error);
        }
    }

  if (!device_path)
    {
      meta_topic (META_DEBUG_WAYLAND,
                  "Only advertising zwp_linux_dmabuf_v1 interface version 3 "
                  "support, no suitable device path could be found");
      protocol_version = 3;
      goto initialize;
    }

  if (stat (device_path, &device_stat) != 0)
    {
      g_warning ("Failed to fetch device file ID for '%s': %s",
                 device_path,
                 g_strerror (errno));
      protocol_version = 3;
      goto initialize;
    }

  device_id = device_stat.st_rdev;

  protocol_version = 5;

initialize:

  dma_buf_manager = g_object_new (META_TYPE_WAYLAND_DMA_BUF_MANAGER, NULL);

  dma_buf_manager->compositor = compositor;
  dma_buf_manager->main_device_id = device_id;

  if (!init_formats (dma_buf_manager, egl_display, device_path,
                     &local_error))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "No supported formats detected: %s", local_error->message);
      return NULL;
    }

  if (!wl_global_create (compositor->wayland_display,
                         &zwp_linux_dmabuf_v1_interface,
                         protocol_version,
                         dma_buf_manager,
                         dma_buf_bind))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create zwp_linux_dmabuf_v1 global");
      return NULL;
    }

  init_default_feedback (dma_buf_manager);

  return g_steal_pointer (&dma_buf_manager);
}

static void
meta_wayland_dma_buf_buffer_finalize (GObject *object)
{
  MetaWaylandDmaBufBuffer *dma_buf = META_WAYLAND_DMA_BUF_BUFFER (object);
  int i;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    g_clear_fd (&dma_buf->fds[i], NULL);

  G_OBJECT_CLASS (meta_wayland_dma_buf_buffer_parent_class)->finalize (object);
}

static void
meta_wayland_dma_buf_buffer_init (MetaWaylandDmaBufBuffer *dma_buf)
{
  int i;

  dma_buf->drm_modifier = DRM_FORMAT_MOD_INVALID;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    dma_buf->fds[i] = -1;
}

static void
meta_wayland_dma_buf_buffer_class_init (MetaWaylandDmaBufBufferClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_wayland_dma_buf_buffer_finalize;
}

static void
meta_wayland_dma_buf_manager_finalize (GObject *object)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    META_WAYLAND_DMA_BUF_MANAGER (object);

  g_clear_pointer (&dma_buf_manager->format_table_file,
                   meta_anonymous_file_free);
  g_clear_pointer (&dma_buf_manager->formats, g_array_unref);
  g_clear_pointer (&dma_buf_manager->default_feedback,
                   meta_wayland_dma_buf_feedback_free);

  G_OBJECT_CLASS (meta_wayland_dma_buf_manager_parent_class)->finalize (object);
}

static void
meta_wayland_dma_buf_manager_class_init (MetaWaylandDmaBufManagerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_wayland_dma_buf_manager_finalize;

  quark_dma_buf_surface_feedback =
    g_quark_from_static_string ("-meta-wayland-dma-buf-surface-feedback");
}

static void
meta_wayland_dma_buf_manager_init (MetaWaylandDmaBufManager *dma_buf)
{
}
