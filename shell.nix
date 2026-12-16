# Development shell for building Epiphany (GNOME Web) from source on NixOS.
# Usage: nix-shell shell.nix
#        meson setup build && ninja -C build
#
# Versions satisfy meson.build requirements as of 2026-12:
#   glib >= 2.84, gtk4 >= 4.21, libadwaita >= 1.8.alpha,
#   webkitgtk-6.0 >= 2.53.90
{ pkgs ? import <nixpkgs> {} }:

# WebKitGTK must be built with ENABLE_EXPERIMENTAL_FEATURES=ON, otherwise
# ENABLE_WK_WEB_EXTENSIONS is off and WebKitWebExtension is a stub:
# webkit_web_extension_new() returns NULL without setting a GError, so
# Epiphany silently ends up with empty extension objects (no names, no
# popups, no content scripts). nixpkgs exposes this via .override.
let
  webkitgtk-experimental = pkgs.webkitgtk_6_0.override {
    enableExperimental = true;
  };
in

pkgs.mkShell {
  packages = with pkgs; [
    # Build tooling
    meson
    ninja
    pkg-config
    gettext
    itstool
    gi-docgen
    blueprint-compiler
    # Core deps (see meson.build)
    glib
    gtk4
    libadwaita
    webkitgtk-experimental
    libsoup_3
    json-glib
    libarchive
    libxml2
    libsecret
    nettle
    glib-networking
    gcr_4
    libportal-gtk4
    libpwquality
    sqlite
    gst_all_1.gstreamer
    gst_all_1.gst-plugins-base
    gsettings-desktop-schemas
    isocodes
    cairo
    gdk-pixbuf
  ];

  # WebKitGTK sandboxing needs this on NixOS
  NIXPKGS_ALLOW_UNFREE = "1";
}
