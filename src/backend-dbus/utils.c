/*
 * Copyright 2013 Canonical Ltd.
 *
 * Authors:
 *   Charles Kerr <charles.kerr@canonical.com>
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 3, as published
 * by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranties of
 * MERCHANTABILITY, SATISFACTORY QUALITY, or FITNESS FOR A PARTICULAR
 * PURPOSE.  See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <unistd.h>

#include "utils.h"

/***
**** Our login1 session and seat
***/

/* Set from logind when neither XDG_SESSION_ID nor XDG_SEAT is in our
   environment, as in a systemd user service */
static gchar * login1_session_id = NULL;
static gchar * login1_seat_id = NULL;

static gboolean
session_env_is_set (void)
{
  return g_getenv ("XDG_SESSION_ID") != NULL || g_getenv ("XDG_SEAT") != NULL;
}

const gchar *
indicator_session_util_get_session_id (void)
{
  return session_env_is_set () ? g_getenv ("XDG_SESSION_ID") : login1_session_id;
}

const gchar *
indicator_session_util_get_seat_id (void)
{
  return session_env_is_set () ? g_getenv ("XDG_SEAT") : login1_seat_id;
}

/***
**** indicator_session_util_get_session_proxies()
***/

struct session_proxy_data
{
  Login1Manager * login1_manager;
  Login1Seat * login1_seat;
  DisplayManagerSeat * dm_seat;
  Accounts * account_manager;

  GCancellable * cancellable;
  int pending;

  indicator_session_util_session_proxies_func callback;
  gpointer user_data;
};

static void
pending_done (struct session_proxy_data * data)
{
  if (!--data->pending)
    {
      data->callback (data->login1_manager,
                      data->login1_seat,
                      data->dm_seat,
                      data->account_manager,
                      data->cancellable,
                      data->user_data);

      g_clear_object (&data->login1_manager);
      g_clear_object (&data->login1_seat);
      g_clear_object (&data->dm_seat);
      g_clear_object (&data->account_manager);
      g_clear_object (&data->cancellable);
      g_free (data);
    }
}

static void
on_proxy_ready_impl (struct session_proxy_data * data,
                     gsize                       member_offset,
                     GError                    * err,
                     gpointer                    proxy)
{
  if (err != NULL)
    {
      if (!g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("%s %s: %s", G_STRLOC, G_STRFUNC, err->message);

      g_error_free (err);
    }
  else
    {
      *((gpointer*)G_STRUCT_MEMBER_P(data, member_offset)) = proxy;
    }

  pending_done (data);
}
    
static void
on_display_manager_seat_proxy_ready (GObject      * o G_GNUC_UNUSED,
                                     GAsyncResult * res,
                                     gpointer       gdata)
{
  gsize offset = G_STRUCT_OFFSET (struct session_proxy_data, dm_seat);
  GError * err = NULL;
  gpointer proxy = display_manager_seat_proxy_new_for_bus_finish (res, &err);
  on_proxy_ready_impl (gdata, offset, err, proxy);
}

static void
on_login1_seat_ready (GObject      * o G_GNUC_UNUSED,
                      GAsyncResult * res,
                      gpointer       gdata)
{
  gsize offset = G_STRUCT_OFFSET (struct session_proxy_data, login1_seat);
  GError * err = NULL;
  gpointer proxy = login1_seat_proxy_new_for_bus_finish (res,  &err);
  on_proxy_ready_impl (gdata, offset, err, proxy);
}

static void
on_login1_manager_ready (GObject      * o G_GNUC_UNUSED,
                         GAsyncResult * res,
                         gpointer       gdata)
{
  gsize offset = G_STRUCT_OFFSET (struct session_proxy_data, login1_manager);
  GError * err = NULL;
  gpointer proxy = login1_manager_proxy_new_for_bus_finish (res, &err);
  on_proxy_ready_impl (gdata, offset, err, proxy);
}

static void
on_accounts_proxy_ready (GObject      * o G_GNUC_UNUSED,
                         GAsyncResult * res,
                         gpointer       gdata)
{
  gsize offset = G_STRUCT_OFFSET (struct session_proxy_data, account_manager);
  GError * err = NULL;
  gpointer proxy = accounts_proxy_new_for_bus_finish (res, &err);
  on_proxy_ready_impl (gdata, offset, err, proxy);
}

static void
start_login1_seat_proxy (struct session_proxy_data * data,
                         const char                * seat_id)
{
  char * path;

  data->pending++;
  path = g_strconcat ("/org/freedesktop/login1/seat/", seat_id, NULL);
  login1_seat_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                                 G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES,
                                 "org.freedesktop.login1",
                                 path,
                                 data->cancellable,
                                 on_login1_seat_ready,
                                 data);
  g_free (path);
}

static void
start_display_manager_seat_proxy (struct session_proxy_data * data,
                                  const char                * seat_path)
{
  data->pending++;
  display_manager_seat_proxy_new_for_bus (
                           G_BUS_TYPE_SYSTEM,
                           G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES,
                           "org.freedesktop.DisplayManager",
                           seat_path,
                           data->cancellable,
                           on_display_manager_seat_proxy_ready, data);
}

static GDBusProxy *
lookup_proxy_finish (GAsyncResult * res)
{
  GError * err = NULL;
  GDBusProxy * proxy = g_dbus_proxy_new_for_bus_finish (res, &err);

  if (err != NULL)
    {
      if (!g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_debug ("%s: %s", G_STRFUNC, err->message);

      g_error_free (err);
    }

  return proxy;
}

static gboolean
cached_property_is (GDBusProxy          * proxy,
                    const char          * name,
                    const GVariantType  * type,
                    GVariant           ** value)
{
  *value = g_dbus_proxy_get_cached_property (proxy, name);

  if (*value != NULL && !g_variant_is_of_type (*value, type))
    g_clear_pointer (value, g_variant_unref);

  return *value != NULL;
}

/* Our LightDM seat: the one seat of the LightDM sessions of our user name */

struct dm_seat_lookup
{
  struct session_proxy_data * data;
  int pending;
  gchar * seat_path;
  gboolean several_seats;
};

static void
dm_seat_lookup_done (struct dm_seat_lookup * lookup)
{
  if (--lookup->pending)
    return;

  if (lookup->several_seats)
    g_warning ("%s: %s has sessions on more than one display manager seat",
               G_STRFUNC, g_get_user_name ());
  else if (lookup->seat_path != NULL)
    start_display_manager_seat_proxy (lookup->data, lookup->seat_path);
  else
    g_debug ("%s: no display manager session of %s", G_STRFUNC, g_get_user_name ());

  pending_done (lookup->data);
  g_free (lookup->seat_path);
  g_free (lookup);
}

static void
on_dm_session_ready (GObject      * o G_GNUC_UNUSED,
                     GAsyncResult * res,
                     gpointer       gdata)
{
  struct dm_seat_lookup * lookup = gdata;
  GDBusProxy * proxy = lookup_proxy_finish (res);
  GVariant * user_name = NULL;
  GVariant * seat = NULL;

  if (proxy != NULL)
    {
      if (cached_property_is (proxy, "UserName", G_VARIANT_TYPE_STRING, &user_name) &&
          cached_property_is (proxy, "Seat", G_VARIANT_TYPE_OBJECT_PATH, &seat))
        {
          const char * seat_path = g_variant_get_string (seat, NULL);

          if (!g_strcmp0 (g_variant_get_string (user_name, NULL), g_get_user_name ()))
            {
              if (lookup->seat_path == NULL)
                lookup->seat_path = g_strdup (seat_path);
              else if (g_strcmp0 (lookup->seat_path, seat_path))
                lookup->several_seats = TRUE;
            }

          g_variant_unref (seat);
        }

      g_clear_pointer (&user_name, g_variant_unref);
      g_object_unref (proxy);
    }

  dm_seat_lookup_done (lookup);
}

static void
on_display_manager_ready (GObject      * o G_GNUC_UNUSED,
                          GAsyncResult * res,
                          gpointer       gdata)
{
  struct dm_seat_lookup * lookup = g_new0 (struct dm_seat_lookup, 1);
  GDBusProxy * proxy = lookup_proxy_finish (res);
  GVariant * sessions;

  lookup->data = gdata;
  lookup->pending = 1;

  if (proxy != NULL)
    {
      if (cached_property_is (proxy, "Sessions", G_VARIANT_TYPE_OBJECT_PATH_ARRAY, &sessions))
        {
          GVariantIter iter;
          const char * path;

          g_variant_iter_init (&iter, sessions);
          while (g_variant_iter_next (&iter, "&o", &path))
            {
              lookup->pending++;
              g_dbus_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                                        G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS |
                                        G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                        NULL,
                                        "org.freedesktop.DisplayManager",
                                        path,
                                        "org.freedesktop.DisplayManager.Session",
                                        lookup->data->cancellable,
                                        on_dm_session_ready, lookup);
            }

          g_variant_unref (sessions);
        }

      g_object_unref (proxy);
    }

  dm_seat_lookup_done (lookup);
}

static void
start_display_manager_seat_lookup (struct session_proxy_data * data)
{
  data->pending++;
  g_dbus_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                            G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS |
                            G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                            NULL,
                            "org.freedesktop.DisplayManager",
                            "/org/freedesktop/DisplayManager",
                            "org.freedesktop.DisplayManager",
                            data->cancellable,
                            on_display_manager_ready, data);
}

/* Our logind session: logind's "auto" session of the caller, which for a
   process outside any session is its user's display session. Only a user
   session of our own uid is taken. */

static void
on_login1_auto_session_ready (GObject      * o G_GNUC_UNUSED,
                              GAsyncResult * res,
                              gpointer       gdata)
{
  struct session_proxy_data * data = gdata;
  GDBusProxy * proxy = lookup_proxy_finish (res);
  GVariant * id = NULL;
  GVariant * class = NULL;
  GVariant * user = NULL;
  GVariant * seat = NULL;

  if (proxy != NULL &&
      cached_property_is (proxy, "Id", G_VARIANT_TYPE_STRING, &id) &&
      cached_property_is (proxy, "Class", G_VARIANT_TYPE_STRING, &class) &&
      cached_property_is (proxy, "User", G_VARIANT_TYPE ("(uo)"), &user) &&
      cached_property_is (proxy, "Seat", G_VARIANT_TYPE ("(so)"), &seat))
    {
      guint32 uid;
      const char * seat_id;

      g_variant_get (user, "(u&o)", &uid, NULL);
      g_variant_get (seat, "(&s&o)", &seat_id, NULL);

      if (uid == getuid () && !g_strcmp0 (g_variant_get_string (class, NULL), "user"))
        {
          g_free (login1_session_id);
          login1_session_id = g_variant_dup_string (id, NULL);

          g_free (login1_seat_id);
          login1_seat_id = *seat_id ? g_strdup (seat_id) : NULL;

          if (login1_seat_id != NULL)
            {
              start_login1_seat_proxy (data, login1_seat_id);

              if (g_getenv ("XDG_SEAT_PATH") == NULL)
                start_display_manager_seat_lookup (data);
            }
        }
      else
        {
          g_debug ("%s: logind session %s is not a user session of ours",
                   G_STRFUNC, g_variant_get_string (id, NULL));
        }
    }

  g_clear_pointer (&id, g_variant_unref);
  g_clear_pointer (&class, g_variant_unref);
  g_clear_pointer (&user, g_variant_unref);
  g_clear_pointer (&seat, g_variant_unref);
  g_clear_object (&proxy);

  pending_done (data);
}

/* helper utility to get the dbus proxies used by the backend-dbus classes */
void
indicator_session_util_get_session_proxies (
                     indicator_session_util_session_proxies_func   func,
                     GCancellable                                * cancellable,
                     gpointer                                      user_data)
{
  struct session_proxy_data * data;
  const char * str;

  data = g_new0 (struct session_proxy_data, 1);
  data->callback = func;
  data->user_data = user_data;
  data->cancellable = g_object_ref (cancellable);

  /* login1 */
  data->pending++;
  login1_manager_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                                    G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES,
                                    "org.freedesktop.login1",
                                    "/org/freedesktop/login1",
                                    data->cancellable,
                                    on_login1_manager_ready, data);

  /* login1 seat */
  if (session_env_is_set ())
    {
      if ((str = g_getenv ("XDG_SEAT")))
        start_login1_seat_proxy (data, str);
    }
  else
    {
      /* the display manager seat is looked up after this, if needed */
      data->pending++;
      g_dbus_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                                G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS,
                                NULL,
                                "org.freedesktop.login1",
                                "/org/freedesktop/login1/session/auto",
                                "org.freedesktop.login1.Session",
                                data->cancellable,
                                on_login1_auto_session_ready, data);
    }

  /* Accounts */
  data->pending++;
  accounts_proxy_new_for_bus (G_BUS_TYPE_SYSTEM,
                              G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES,
                              "org.freedesktop.Accounts",
                              "/org/freedesktop/Accounts",
                              data->cancellable,
                              on_accounts_proxy_ready, data);

  /* DisplayManager seat */
  if ((str = g_getenv ("XDG_SEAT_PATH")))
    start_display_manager_seat_proxy (data, str);
}
