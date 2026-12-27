// A restricted Documents service backed by per-app file copies. It never
// advertises shared FUSE views, directory export, or host administration.
void document_options(GtkFileChooser *dialog, Request &state)
{
    auto app = desk::application(desk::identity(bus_, identities_, state.sender.c_str()));
    if (app.empty())
        return;
    auto *area = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    state.remember =
        gtk_check_button_new_with_label(("Remember access to selected desktop files for " + app).c_str());
    gtk_box_pack_end(area, state.remember, false, false, 4);
    gtk_widget_show(state.remember);
    if (docs_.remembered(app).empty())
        return;
    auto *forget = gtk_button_new_with_label(("Revoke remembered file access for " + app).c_str());
    g_object_set_data_full(G_OBJECT(forget), "recipient", g_strdup(app.c_str()), g_free);
    g_signal_connect(forget, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer data) {
                         auto *self = static_cast<Portal *>(data);
                         const auto *id =
                             static_cast<const char *>(g_object_get_data(G_OBJECT(button), "recipient"));
                         try {
                             for (auto &key : self->docs_.remembered(id))
                                 self->docs_.revoke(id, key);
                             gtk_button_set_label(button, "Remembered file access revoked");
                             gtk_widget_set_sensitive(GTK_WIDGET(button), false);
                         } catch (const std::exception &e) {
                             gtk_button_set_label(button, "Revocation incomplete. Retry");
                             g_printerr("DocumentRevoke: %s\n", e.what());
                         }
                     }),
                     this);
    gtk_box_pack_end(area, forget, false, false, 4);
    gtk_widget_show(forget);
}

void document_call(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
{
    auto app = desk::application(desk::identity(bus_, identities_, sender));
    if (app.empty()) {
        denied(call);
        return;
    }
    auto mount = desk::copies(docs_.work, app);
    if (method == "GetMountPoint") {
        g_dbus_method_invocation_return_value(call, g_variant_new("(^ay)", mount.c_str()));
        return;
    }
    if (method == "Add") {
        int index;
        gboolean reuse, persist;
        g_variant_get(params, "(hbb)", &index, &reuse, &persist);
        desk::Fd incoming(desk::Shared::extract(call, index));
        struct stat st {
        };
        int flags = fcntl(incoming.n, F_GETFL);
        if (flags < 0 || !(flags & O_PATH) || fstat(incoming.n, &st) || !S_ISREG(st.st_mode)) {
            fail(call, "InvalidArgument", "Expected O_PATH to a regular file");
            return;
        }
        // The chooser is the only authority for persistent desktop access.
        if (reuse)
            for (auto &[id, grant] : docs_.grants) {
                if (grant.app != app || (persist && !grant.persistent) || fs::is_symlink(grant.copy.parent_path()))
                    continue;
                auto s = desk::stamp(grant.copy);
                if (s && ((st.st_dev == s->st.st_dev && st.st_ino == s->st.st_ino) ||
                          (grant.original.empty() && grant.source == desk::Stamp{st}))) {
                    g_dbus_method_invocation_return_value(call, g_variant_new("(s)", id.c_str()));
                    return;
                }
            }
        if (persist) {
            fail(call, "NotAllowed", "Remember access in the Linux file chooser first");
            return;
        }
        auto name = fs::read_symlink(desk::descriptor_path(incoming.n)).filename();
        auto id = desk::take(g_uuid_string_random());
        auto copy = desk::receive(mount, incoming.n, name, false, id);
        docs_.grants.emplace(id, desk::Documents::Grant{app, {}, copy, false, false, desk::Stamp{st}});
        g_dbus_method_invocation_return_value(call, g_variant_new("(s)", id.c_str()));
        return;
    }
    const char *id;
    g_variant_get_child(params, 0, "&s", &id);
    auto grant = docs_.grants.find(id);
    if (grant == docs_.grants.end() || grant->second.app != app) {
        denied(call);
        return;
    }
    if (method == "Delete") {
        // Only owner-created snapshots confer delete permission.
        if (!grant->second.original.empty()) {
            denied(call);
            return;
        }
        docs_.revoke(app, id);
    } else {
        const char *target;
        g_variant_get_child(params, 1, "&s", &target);
        if (app != target) {
            denied(call);
            return;
        }
        Variant permissions(g_variant_get_child_value(params, 2), g_variant_unref);
        bool read = false, write = false;
        GVariantIter iter;
        const char *permission;
        g_variant_iter_init(&iter, permissions.get());
        while (g_variant_iter_next(&iter, "&s", &permission)) {
            if (!strcmp(permission, "read"))
                read = true;
            else if (!strcmp(permission, "write"))
                write = true;
            else
                throw std::invalid_argument("Expected read or write");
        }
        if (read || write)
            docs_.revoke(app, id, !read);
    }
    g_dbus_method_invocation_return_value(call, nullptr);
}
void setup_documents()
{
    docs_.restore();
    static constexpr auto xml = R"doc(<node><interface name="org.freedesktop.portal.Documents">
      <property name="version" type="u" access="read"/>
      <method name="GetMountPoint"><arg type="ay" direction="out"/></method>
      <method name="Add"><arg type="h"/><arg type="b"/><arg type="b"/><arg type="s" direction="out"/></method>
      <method name="RevokePermissions"><arg type="s"/><arg type="s"/><arg type="as"/></method>
      <method name="Delete"><arg type="s"/></method>
    </interface></node>)doc";
    static const GDBusInterfaceVTable table{
        +[](GDBusConnection *, const char *sender, const char *, const char *, const char *method,
            GVariant *params, GDBusMethodInvocation *call, gpointer data) {
            try {
                static_cast<Portal *>(data)->document_call(sender, method, params, call);
            } catch (const std::invalid_argument &e) {
                fail(call, "InvalidArgument", e.what());
            } catch (const std::exception &e) {
                fail(call, "Failed", e.what());
            }
        },
        property,
        nullptr,
        {nullptr}};
    GError *error = nullptr;
    InterfaceInfo doc_info(g_dbus_node_info_new_for_xml(xml, &error), g_dbus_node_info_unref);
    desk::success(error);
    auto id = g_dbus_connection_register_object(bus_, documents_path, doc_info->interfaces[0], &table, this,
                                                nullptr, &error);
    desk::success(error);
    registrations_.push_back(id);
}
