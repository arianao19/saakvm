/* StatusNotifierItem (KDE, GNOME with the AppIndicator extension, waybar, and others)
 * with a com.canonical.dbusmenu menu, on libdbus. Messages are taken off the queue
 * one at a time from the GUI's poll() loop: no main loop, no threads. Unknown calls
 * get an error reply at once so a host never waits on us. */
#define _POSIX_C_SOURCE 200809L

#include <dbus/dbus.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "sni.h"

#define ITEM "/StatusNotifierItem"
#define MENU "/MenuBar"
#define ITEM_IFACE "org.kde.StatusNotifierItem"
#define MENU_IFACE "com.canonical.dbusmenu"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define PROPS "org.freedesktop.DBus.Properties"

enum { SEPARATOR = 5 };

static DBusConnection *bus;
static char name[64];
static int registered, running;
static unsigned char icon[SNI_ICON * SNI_ICON * 4];  /* ARGB32 in network byte order, as SNI wants */
static char tooltip[128] = "Stopped";
static dbus_uint32_t revision = 1;

static const char *const item_props[] = {"Category", "Id", "Title", "Status", "WindowId", "IconName",
                                         "IconPixmap", "ToolTip", "ItemIsMenu", "Menu", NULL};
static const char *const menu_props[] = {"Version", "TextDirection", "Status", NULL};
static const int children[] = {SNI_RUN, SNI_SHOW, SEPARATOR, SNI_QUIT};

static void open_variant(DBusMessageIter *it, const char *sig, DBusMessageIter *v)
{
    dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, sig, v);
}

static void put_basic(DBusMessageIter *it, int type, const void *value)
{
    char sig[2] = {(char)type, 0};
    DBusMessageIter v;
    open_variant(it, sig, &v);
    dbus_message_iter_append_basic(&v, type, value);
    dbus_message_iter_close_container(it, &v);
}

static void put_string(DBusMessageIter *it, const char *s)
{
    put_basic(it, DBUS_TYPE_STRING, &s);
}

/* a(iiay): one pixmap. */
static void put_pixmaps(DBusMessageIter *it)
{
    DBusMessageIter array, pix, bytes;
    dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, "(iiay)", &array);
    dbus_int32_t side = SNI_ICON;
    const unsigned char *data = icon;
    dbus_message_iter_open_container(&array, DBUS_TYPE_STRUCT, NULL, &pix);
    dbus_message_iter_append_basic(&pix, DBUS_TYPE_INT32, &side);
    dbus_message_iter_append_basic(&pix, DBUS_TYPE_INT32, &side);
    dbus_message_iter_open_container(&pix, DBUS_TYPE_ARRAY, "y", &bytes);
    dbus_message_iter_append_fixed_array(&bytes, DBUS_TYPE_BYTE, &data, sizeof icon);
    dbus_message_iter_close_container(&pix, &bytes);
    dbus_message_iter_close_container(&array, &pix);
    dbus_message_iter_close_container(it, &array);
}

/* Appends the variant value of an item property; 0 if there is no such property. */
static int item_prop(DBusMessageIter *it, const char *prop)
{
    DBusMessageIter v, s;
    dbus_int32_t zero = 0;
    dbus_bool_t no = 0;
    const char *empty = "", *title = "Saakvm", *path = MENU;
    if (!strcmp(prop, "Category"))
        put_string(it, "Hardware");
    else if (!strcmp(prop, "Id"))
        put_string(it, "saakvm");
    else if (!strcmp(prop, "Title"))
        put_string(it, title);
    else if (!strcmp(prop, "Status"))
        put_string(it, "Active");
    else if (!strcmp(prop, "WindowId"))
        put_basic(it, DBUS_TYPE_INT32, &zero);
    else if (!strcmp(prop, "IconName"))
        put_string(it, empty);
    else if (!strcmp(prop, "ItemIsMenu"))
        put_basic(it, DBUS_TYPE_BOOLEAN, &no);
    else if (!strcmp(prop, "Menu"))
        put_basic(it, DBUS_TYPE_OBJECT_PATH, &path);
    else if (!strcmp(prop, "IconPixmap")) {
        open_variant(it, "a(iiay)", &v);
        put_pixmaps(&v);
        dbus_message_iter_close_container(it, &v);
    } else if (!strcmp(prop, "ToolTip")) {  /* (icon name, pixmaps, title, text) */
        const char *text = tooltip;
        open_variant(it, "(sa(iiay)ss)", &v);
        dbus_message_iter_open_container(&v, DBUS_TYPE_STRUCT, NULL, &s);
        dbus_message_iter_append_basic(&s, DBUS_TYPE_STRING, &empty);
        put_pixmaps(&s);
        dbus_message_iter_append_basic(&s, DBUS_TYPE_STRING, &title);
        dbus_message_iter_append_basic(&s, DBUS_TYPE_STRING, &text);
        dbus_message_iter_close_container(&v, &s);
        dbus_message_iter_close_container(it, &v);
    } else
        return 0;
    return 1;
}

static int menu_prop(DBusMessageIter *it, const char *prop)
{
    dbus_uint32_t version = 3;
    if (!strcmp(prop, "Version"))
        put_basic(it, DBUS_TYPE_UINT32, &version);
    else if (!strcmp(prop, "TextDirection"))
        put_string(it, "ltr");
    else if (!strcmp(prop, "Status"))
        put_string(it, "normal");
    else
        return 0;
    return 1;
}

static void put_entry(DBusMessageIter *dict, const char *key, const char *value)
{
    DBusMessageIter e;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    put_string(&e, value);
    dbus_message_iter_close_container(dict, &e);
}

static void put_item_props(DBusMessageIter *it, int id)
{
    DBusMessageIter dict;
    dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, "{sv}", &dict);
    if (id == 0)
        put_entry(&dict, "children-display", "submenu");
    else if (id == SEPARATOR)
        put_entry(&dict, "type", "separator");
    else
        put_entry(&dict, "label", id == SNI_RUN ? (running ? "Stop" : "Start") : id == SNI_SHOW ? "Settings" : "Quit");
    dbus_message_iter_close_container(it, &dict);
}

/* (ia{sv}av): the root holds the four entries; they hold nothing. */
static void put_layout(DBusMessageIter *it, int id, int depth)
{
    DBusMessageIter node, kids, v;
    dbus_int32_t self = id;
    dbus_message_iter_open_container(it, DBUS_TYPE_STRUCT, NULL, &node);
    dbus_message_iter_append_basic(&node, DBUS_TYPE_INT32, &self);
    put_item_props(&node, id);
    dbus_message_iter_open_container(&node, DBUS_TYPE_ARRAY, "v", &kids);
    for (int i = 0; id == 0 && depth != 0 && i < (int)(sizeof children / sizeof *children); ++i) {
        open_variant(&kids, "(ia{sv}av)", &v);
        put_layout(&v, children[i], 0);
        dbus_message_iter_close_container(&kids, &v);
    }
    dbus_message_iter_close_container(&node, &kids);
    dbus_message_iter_close_container(it, &node);
}

static int known_item(int id)
{
    return id == 0 || id == SNI_RUN || id == SNI_SHOW || id == SEPARATOR || id == SNI_QUIT;
}

static void reply(DBusMessage *answer)
{
    if (answer) {
        dbus_connection_send(bus, answer, NULL);
        dbus_message_unref(answer);
    }
}

static void fail(DBusMessage *call, const char *error)
{
    if (!dbus_message_get_no_reply(call))
        reply(dbus_message_new_error(call, error, "not supported"));
}

static void signal_bus(const char *path, const char *iface, const char *member)
{
    DBusMessage *m = dbus_message_new_signal(path, iface, member);
    if (!m)
        return;
    if (!strcmp(member, "LayoutUpdated")) {
        dbus_int32_t root = 0;
        dbus_message_append_args(m, DBUS_TYPE_UINT32, &revision, DBUS_TYPE_INT32, &root, DBUS_TYPE_INVALID);
    }
    dbus_connection_send(bus, m, NULL);
    dbus_message_unref(m);
}

static void register_item(void)
{
    DBusMessage *m = dbus_message_new_method_call(WATCHER, "/StatusNotifierWatcher", WATCHER,
                                                  "RegisterStatusNotifierItem");
    const char *service = name;
    registered = 0;
    if (!m || !dbus_message_append_args(m, DBUS_TYPE_STRING, &service, DBUS_TYPE_INVALID)) {
        if (m)
            dbus_message_unref(m);
        return;
    }
    DBusMessage *r = dbus_connection_send_with_reply_and_block(bus, m, 1000, NULL);
    dbus_message_unref(m);
    if (r) {
        registered = dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
        dbus_message_unref(r);
    }
}

static void drop_bus(void)
{
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
    bus = NULL;
    registered = 0;
}

void sni_open(void)
{
    int fd = -1;
    bus = dbus_bus_get_private(DBUS_BUS_SESSION, NULL);
    if (!bus)
        return;
    dbus_connection_set_exit_on_disconnect(bus, 0);  /* a lost bus only loses the icon */
    snprintf(name, sizeof name, "org.kde.StatusNotifierItem-%ld-1", (long)getpid());
    if (dbus_bus_request_name(bus, name, DBUS_NAME_FLAG_DO_NOT_QUEUE, NULL) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER
        || !dbus_connection_get_unix_fd(bus, &fd)) {
        drop_bus();
        return;
    }
    /* A tray that starts or restarts later gets the icon too. */
    dbus_bus_add_match(bus, "type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',"
                            "arg0='" WATCHER "'", NULL);
    register_item();
}

int sni_fd(void)
{
    int fd = -1;
    return bus && dbus_connection_get_unix_fd(bus, &fd) ? fd : -1;
}

int sni_shown(void)
{
    return bus && registered;
}

void sni_update(int now_running, const uint32_t argb[SNI_ICON * SNI_ICON], const char *status)
{
    if (!bus)
        return;
    running = now_running;
    for (int i = 0; i < SNI_ICON * SNI_ICON; ++i) {
        icon[4 * i] = (unsigned char)(argb[i] >> 24);
        icon[4 * i + 1] = (unsigned char)(argb[i] >> 16);
        icon[4 * i + 2] = (unsigned char)(argb[i] >> 8);
        icon[4 * i + 3] = (unsigned char)argb[i];
    }
    snprintf(tooltip, sizeof tooltip, "%s", status);
    ++revision;
    signal_bus(ITEM, ITEM_IFACE, "NewIcon");
    signal_bus(ITEM, ITEM_IFACE, "NewToolTip");
    signal_bus(MENU, MENU_IFACE, "LayoutUpdated");
    dbus_connection_flush(bus);
}

/* Some hosts and bindings read the interfaces before using them. */
static void introspect(DBusMessage *m, int item)
{
    static const char head[] =
        "<node><interface name=\"org.freedesktop.DBus.Introspectable\"><method name=\"Introspect\">"
        "<arg type=\"s\" direction=\"out\"/></method></interface>"
        "<interface name=\"" PROPS "\"><method name=\"Get\"><arg type=\"s\" direction=\"in\"/>"
        "<arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>"
        "<method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/>"
        "</method></interface>";
    static const char item_xml[] =
        "<interface name=\"" ITEM_IFACE "\">"
        "<property name=\"Category\" type=\"s\" access=\"read\"/><property name=\"Id\" type=\"s\" access=\"read\"/>"
        "<property name=\"Title\" type=\"s\" access=\"read\"/><property name=\"Status\" type=\"s\" access=\"read\"/>"
        "<property name=\"WindowId\" type=\"i\" access=\"read\"/><property name=\"IconName\" type=\"s\" access=\"read\"/>"
        "<property name=\"IconPixmap\" type=\"a(iiay)\" access=\"read\"/>"
        "<property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>"
        "<property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/><property name=\"Menu\" type=\"o\" access=\"read\"/>"
        "<method name=\"Activate\"><arg type=\"i\"/><arg type=\"i\"/></method>"
        "<method name=\"SecondaryActivate\"><arg type=\"i\"/><arg type=\"i\"/></method>"
        "<method name=\"ContextMenu\"><arg type=\"i\"/><arg type=\"i\"/></method>"
        "<method name=\"Scroll\"><arg type=\"i\"/><arg type=\"s\"/></method>"
        "<signal name=\"NewIcon\"/><signal name=\"NewToolTip\"/></interface></node>";
    static const char menu_xml[] =
        "<interface name=\"" MENU_IFACE "\">"
        "<property name=\"Version\" type=\"u\" access=\"read\"/>"
        "<property name=\"TextDirection\" type=\"s\" access=\"read\"/>"
        "<property name=\"Status\" type=\"s\" access=\"read\"/>"
        "<method name=\"GetLayout\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/>"
        "<arg type=\"as\" direction=\"in\"/><arg type=\"u\" direction=\"out\"/>"
        "<arg type=\"(ia{sv}av)\" direction=\"out\"/></method>"
        "<method name=\"GetGroupProperties\"><arg type=\"ai\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/>"
        "<arg type=\"a(ia{sv})\" direction=\"out\"/></method>"
        "<method name=\"Event\"><arg type=\"i\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
        "<arg type=\"v\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>"
        "<method name=\"EventGroup\"><arg type=\"a(isvu)\" direction=\"in\"/><arg type=\"ai\" direction=\"out\"/></method>"
        "<method name=\"AboutToShow\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
        "<method name=\"AboutToShowGroup\"><arg type=\"ai\" direction=\"in\"/><arg type=\"ai\" direction=\"out\"/>"
        "<arg type=\"ai\" direction=\"out\"/></method>"
        "<signal name=\"LayoutUpdated\"><arg type=\"u\"/><arg type=\"i\"/></signal></interface></node>";
    char xml[sizeof head + sizeof menu_xml + sizeof item_xml];
    snprintf(xml, sizeof xml, "%s%s", head, item ? item_xml : menu_xml);
    const char *text = xml;
    DBusMessage *r = dbus_message_new_method_return(m);
    if (r && dbus_message_append_args(r, DBUS_TYPE_STRING, &text, DBUS_TYPE_INVALID))
        reply(r);
    else if (r)
        dbus_message_unref(r);
}

/* Properties.Get and GetAll for either object. */
static void properties(DBusMessage *m, int item)
{
    const char *iface = NULL, *prop = NULL;
    const char *const *names = item ? item_props : menu_props;
    int (*put)(DBusMessageIter *, const char *) = item ? item_prop : menu_prop;
    DBusMessage *r = NULL;
    DBusMessageIter it, dict, e;
    if (dbus_message_is_method_call(m, PROPS, "Get")
        && dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID)) {
        if (!(r = dbus_message_new_method_return(m)))
            return;
        dbus_message_iter_init_append(r, &it);
        if (!put(&it, prop)) {
            dbus_message_unref(r);
            fail(m, "org.freedesktop.DBus.Error.UnknownProperty");
            return;
        }
    } else if (dbus_message_is_method_call(m, PROPS, "GetAll")) {
        if (!(r = dbus_message_new_method_return(m)))
            return;
        dbus_message_iter_init_append(r, &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
        for (int i = 0; names[i]; ++i) {
            dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &e);
            dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &names[i]);
            put(&e, names[i]);
            dbus_message_iter_close_container(&dict, &e);
        }
        dbus_message_iter_close_container(&it, &dict);
    } else {
        fail(m, "org.freedesktop.DBus.Error.UnknownMethod");
        return;
    }
    reply(r);
}

static int is_click(dbus_int32_t id, const char *event)
{
    return !strcmp(event, "clicked") && id >= SNI_SHOW && id <= SNI_QUIT;
}

/* The item clicked in an EventGroup's a(isvu), 0 if none. The types come from the caller:
 * get_basic writes as many bytes as the value has, and libdbus aborts on a container. */
static int group_click(DBusMessage *m)
{
    DBusMessageIter in, list, ev;
    if (!dbus_message_iter_init(m, &in) || dbus_message_iter_get_arg_type(&in) != DBUS_TYPE_ARRAY)
        return 0;
    dbus_message_iter_recurse(&in, &list);
    for (; dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRUCT; dbus_message_iter_next(&list)) {
        dbus_int32_t id;
        const char *event;
        dbus_message_iter_recurse(&list, &ev);
        if (dbus_message_iter_get_arg_type(&ev) != DBUS_TYPE_INT32)
            return 0;
        dbus_message_iter_get_basic(&ev, &id);
        if (!dbus_message_iter_next(&ev) || dbus_message_iter_get_arg_type(&ev) != DBUS_TYPE_STRING)
            return 0;
        dbus_message_iter_get_basic(&ev, &event);
        if (is_click(id, event))
            return id;
    }
    return 0;
}

static int menu_call(DBusMessage *m)
{
    DBusMessage *r = NULL;
    DBusMessageIter it, a, b;
    dbus_int32_t id = 0, depth = -1;
    const char *event = NULL;
    if (dbus_message_is_method_call(m, MENU_IFACE, "GetLayout")) {
        dbus_message_get_args(m, NULL, DBUS_TYPE_INT32, &id, DBUS_TYPE_INT32, &depth, DBUS_TYPE_INVALID);
        if (!known_item(id)) {
            fail(m, "org.freedesktop.DBus.Error.InvalidArgs");
            return 0;
        }
        if (!(r = dbus_message_new_method_return(m)))
            return 0;
        dbus_message_iter_init_append(r, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &revision);
        put_layout(&it, id, depth);
    } else if (dbus_message_is_method_call(m, MENU_IFACE, "GetGroupProperties")) {
        DBusMessageIter in, ids;
        if (!(r = dbus_message_new_method_return(m)))
            return 0;
        dbus_message_iter_init_append(r, &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(ia{sv})", &a);
        if (dbus_message_iter_init(m, &in) && dbus_message_iter_get_arg_type(&in) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&in, &ids);
            for (; dbus_message_iter_get_arg_type(&ids) == DBUS_TYPE_INT32; dbus_message_iter_next(&ids)) {
                dbus_message_iter_get_basic(&ids, &id);
                if (!known_item(id))
                    continue;
                dbus_message_iter_open_container(&a, DBUS_TYPE_STRUCT, NULL, &b);
                dbus_message_iter_append_basic(&b, DBUS_TYPE_INT32, &id);
                put_item_props(&b, id);
                dbus_message_iter_close_container(&a, &b);
            }
        }
        dbus_message_iter_close_container(&it, &a);
    } else if (dbus_message_is_method_call(m, MENU_IFACE, "Event")) {
        dbus_message_get_args(m, NULL, DBUS_TYPE_INT32, &id, DBUS_TYPE_STRING, &event, DBUS_TYPE_INVALID);
        if (!dbus_message_get_no_reply(m))
            reply(dbus_message_new_method_return(m));
        return event && is_click(id, event) ? id : 0;
    } else if (dbus_message_is_method_call(m, MENU_IFACE, "EventGroup")) {
        if ((r = dbus_message_new_method_return(m))) {
            dbus_message_iter_init_append(r, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "i", &a);
            dbus_message_iter_close_container(&it, &a);
            reply(r);
        }
        return group_click(m);
    } else if (dbus_message_is_method_call(m, MENU_IFACE, "AboutToShow")) {
        dbus_bool_t no = 0;
        if ((r = dbus_message_new_method_return(m)))
            dbus_message_append_args(r, DBUS_TYPE_BOOLEAN, &no, DBUS_TYPE_INVALID);
    } else if (dbus_message_is_method_call(m, MENU_IFACE, "AboutToShowGroup")) {
        if (!(r = dbus_message_new_method_return(m)))
            return 0;
        dbus_message_iter_init_append(r, &it);
        for (int i = 0; i < 2; ++i) {  /* updatesNeeded, idErrors: both empty */
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "i", &a);
            dbus_message_iter_close_container(&it, &a);
        }
    } else {
        fail(m, "org.freedesktop.DBus.Error.UnknownMethod");
        return 0;
    }
    reply(r);
    return 0;
}

static int item_call(DBusMessage *m)
{
    int action = dbus_message_is_method_call(m, ITEM_IFACE, "Activate") ? SNI_TOGGLE : 0;
    if (action || dbus_message_is_method_call(m, ITEM_IFACE, "SecondaryActivate")
        || dbus_message_is_method_call(m, ITEM_IFACE, "ContextMenu")
        || dbus_message_is_method_call(m, ITEM_IFACE, "Scroll")) {
        if (!dbus_message_get_no_reply(m))
            reply(dbus_message_new_method_return(m));
        return action;
    }
    fail(m, "org.freedesktop.DBus.Error.UnknownMethod");
    return 0;
}

int sni_dispatch(void)
{
    if (!bus)
        return 0;
    dbus_connection_read_write(bus, 0);
    if (!dbus_connection_get_is_connected(bus)) {  /* else poll() wakes on the dead socket forever */
        int was = registered;
        drop_bus();
        return was ? SNI_SHOW : 0;
    }
    DBusMessage *m;
    int action = 0;
    while (!action && (m = dbus_connection_pop_message(bus))) {
        const char *path = dbus_message_get_path(m);
        int type = dbus_message_get_type(m);
        if (type == DBUS_MESSAGE_TYPE_SIGNAL && dbus_message_is_signal(m, "org.freedesktop.DBus", "NameOwnerChanged")) {
            const char *who = NULL, *old = NULL, *now = NULL;
            if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &who, DBUS_TYPE_STRING, &old,
                                      DBUS_TYPE_STRING, &now, DBUS_TYPE_INVALID) && !strcmp(who, WATCHER)) {
                int was = registered;
                if (now[0])
                    register_item();
                else
                    registered = 0;
                if (was && !registered)
                    action = SNI_SHOW;  /* the tray went away: the window is all that is left */
            }
        } else if (type == DBUS_MESSAGE_TYPE_METHOD_CALL && path && (!strcmp(path, ITEM) || !strcmp(path, MENU))
                   && dbus_message_is_method_call(m, "org.freedesktop.DBus.Introspectable", "Introspect"))
            introspect(m, !strcmp(path, ITEM));
        else if (type == DBUS_MESSAGE_TYPE_METHOD_CALL && path && !strcmp(path, ITEM))
            action = dbus_message_has_interface(m, PROPS) ? (properties(m, 1), 0) : item_call(m);
        else if (type == DBUS_MESSAGE_TYPE_METHOD_CALL && path && !strcmp(path, MENU))
            action = dbus_message_has_interface(m, PROPS) ? (properties(m, 0), 0) : menu_call(m);
        else if (type == DBUS_MESSAGE_TYPE_METHOD_CALL)
            fail(m, "org.freedesktop.DBus.Error.UnknownObject");
        dbus_message_unref(m);
    }
    dbus_connection_flush(bus);
    return action;
}
