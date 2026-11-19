/*
 * meta-launcher-stub.c: logind-less stand-in for meta-launcher.c
 *
 * Embedded targets without systemd run the native backend as root and
 * rely on DRM first-opener master semantics (see meta-device-pool.c).
 * The stub keeps the launcher API surface intact: the launcher looks
 * valid, reports seat0 and an active controller session, while the
 * session proxy stays NULL which switches meta_device_pool_open() to
 * plain device opens.
 */

#include <gio/gio.h>

#include "backends/meta-launcher.h"

struct _MetaLauncher
{
  GObject parent_instance;
};

G_DEFINE_TYPE (MetaLauncher, meta_launcher, G_TYPE_OBJECT)

static void
meta_launcher_init (MetaLauncher *launcher)
{
}

static void
meta_launcher_class_init (MetaLauncherClass *klass)
{
}

MetaLauncher *
meta_launcher_new (MetaBackend        *backend,
                   MetaLauncherFlags   flags,
                   GError            **error)
{
  return g_object_new (META_TYPE_LAUNCHER, NULL);
}

gboolean
meta_launcher_activate_vt (MetaLauncher  *self,
                           signed char    vt,
                           GError       **error)
{
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
               "Can't switch VT without logind");
  return FALSE;
}

gboolean
meta_launcher_is_session_active (MetaLauncher *launcher)
{
  return TRUE;
}

gboolean
meta_launcher_is_session_controller (MetaLauncher *launcher)
{
  return TRUE;
}

const char *
meta_launcher_get_seat_id (MetaLauncher *launcher)
{
  return "seat0";
}

MetaDBusLogin1Session *
meta_launcher_get_session_proxy (MetaLauncher *launcher)
{
  return NULL;
}

MetaBackend *
meta_launcher_get_backend (MetaLauncher *launcher)
{
  return NULL;
}
