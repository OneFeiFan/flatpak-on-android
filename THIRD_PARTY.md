# Third-party components

The initial release contains project source, documentation, website icons and test fixtures. It does not bundle third-party executables, distribution packages, drivers, Android images, installed Flatpak apps or SDKs. The [MIT license](LICENSE) covers this project's original material. Project and product names identify the components used. This is an independent project.

| Component | Use |
| --- | --- |
| [Lucide](https://lucide.dev/) | Local line icons from lucide-static 0.468.0, recolored for the website. See the [ISC and MIT notices](docs/icons/LICENSE). |
| [Flatpak](https://github.com/flatpak/flatpak), [Bubblewrap](https://github.com/containers/bubblewrap), [xdg-dbus-proxy](https://github.com/flatpak/xdg-dbus-proxy) | Application metadata, compatible launch arguments and bus filtering |
| [PRoot](https://github.com/proot-me/proot), [Termux:X11](https://github.com/termux/termux-x11) | Path translation and the X11 display |
| [XDG Desktop Portal](https://github.com/flatpak/xdg-desktop-portal), [GTK and GLib](https://www.gtk.org/), [D-Bus](https://www.freedesktop.org/wiki/Software/dbus/) | Portal protocols, UI and session services |
| [json-c](https://github.com/json-c/json-c), [libarchive](https://libarchive.org/), [libxml2](https://gitlab.gnome.org/GNOME/libxml2), [glibc](https://www.gnu.org/software/libc/), [X.Org](https://www.x.org/) | Build and runtime libraries |
| [Debian](https://www.debian.org/), [PipeWire](https://pipewire.org/), [PulseAudio](https://www.freedesktop.org/wiki/Software/PulseAudio/), [libei](https://libinput.pages.freedesktop.org/libei/) | Optional guest preparation, media services and input tests |
| [Mesa](https://www.mesa3d.org/), [Mesa for Android containers](https://github.com/lfdevs/mesa-for-android-container), [virglrenderer](https://gitlab.freedesktop.org/virgl/virglrenderer) | Optional graphics paths |

When redistributing your own builds, inventory the exact libraries, static objects, distribution packages and overlays you used. Check the corresponding license and source-distribution terms separately. The Android SDK, local signing keys and drivers are external inputs.
