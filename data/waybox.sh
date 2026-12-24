#!/bin/sh

if test -z "$XDG_CONFIG_HOME";
then
    XDG_CONFIG_HOME=${XDG_CONFIG_HOME:-$HOME/.config}
    export XDG_CONFIG_HOME
fi

WB_USER_CONF_DIR=$XDG_CONFIG_HOME/waybox
WB_SYS_CONF_DIR=@sysconfdir@/xdg/waybox
# Seemingly, Openbox hard-coded ~/.config/openbox rather than using
# $XDG_CONFIG_HOME. Older versions of Openbox used ~/.openbox and would
# continue to use it if available.
test -d ~/.openbox && OB_USER_CONF_DIR=~/.openbox || OB_USER_CONF_DIR=~/.config/openbox
OB_SYS_CONF_DIR=@sysconfdir@/xdg/openbox

_()
{
    if which gettext.sh >/dev/null 2>&1;
    then
        . gettext.sh
        TEXTDOMAIN=@package@
        export TEXTDOMAIN
        TEXTDOMAINDIR=@localedir@
        export TEXTDOMAINDIR
        eval_gettext "$1"
        echo
    else
        # The message as text, not a format (a % in it is just a %).
        printf '%s\n' "$1"
    fi
}

# Quote a path for the --startup command (run with sh -c).
shell_quote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

# Load the environment variables: the system's file, then the user's over it
# (so that one needs only what differs).
if test -f "$WB_SYS_CONF_DIR/environment" || test -f "$WB_USER_CONF_DIR/environment";
then
    if test -f "$WB_SYS_CONF_DIR/environment";
    then
        # A user's file that runs the X initialization itself (a copy of the
        # system's does): only there, not twice.
        if grep -qs '^[^#]*xinitrc\.d' "$WB_USER_CONF_DIR/environment";
        then
            WB_SKIP_XINITRC=yes
        fi
        . "$WB_SYS_CONF_DIR/environment"
        unset WB_SKIP_XINITRC
    fi
    if test -f "$WB_USER_CONF_DIR/environment";
    then
        . "$WB_USER_CONF_DIR/environment"
    fi
elif test -f "$OB_USER_CONF_DIR/environment";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    . "$OB_USER_CONF_DIR/environment";
elif test -f "$OB_SYS_CONF_DIR/environment";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    . "$OB_SYS_CONF_DIR/environment";
fi

# Icon theme stand-ins wbconf made (a missing fallback theme, filled from a
# complete one) go once the real theme of that name is installed: being in
# the user's folder, the stand-in would otherwise hide it.
wb_icons_home="${XDG_DATA_HOME:-$HOME/.local/share}/icons"
for wb_stand_in in "$wb_icons_home"/*/index.theme; do
    test -f "$wb_stand_in" || continue
    grep -qx 'X-Waybox-Stand-In=true' "$wb_stand_in" || continue
    wb_theme=$(basename "$(dirname "$wb_stand_in")")
    wb_old_ifs=$IFS
    IFS=:
    for wb_dir in ${XDG_DATA_DIRS:-/usr/local/share:/usr/share}; do
        if test -f "$wb_dir/icons/$wb_theme/index.theme" &&
                ! grep -qx 'X-Waybox-Stand-In=true' "$wb_dir/icons/$wb_theme/index.theme"; then
            rm -f "$wb_stand_in" && rmdir "$(dirname "$wb_stand_in")" 2>/dev/null
            break
        fi
    done
    IFS=$wb_old_ifs
done
unset wb_icons_home wb_stand_in wb_theme wb_dir wb_old_ifs

# Launch options set in wbconf: put back in effect where a package update
# or an app rewrote a desktop entry since (quick, and needs no display).
if test -f "$WB_USER_CONF_DIR/launch-options" && test -x "@bindir@/wbconf";
then
    "@bindir@/wbconf" --apply-launch-options
fi

# Get the autostart script to use
#
# Openbox calls the autostart script from the XDG autostart script, so we don't
# need to run the autostart script twice if only the Openbox scripts are
# available
if test -x "$WB_USER_CONF_DIR/autostart";
then
    WB_AUTOSTART=$(shell_quote "$WB_USER_CONF_DIR/autostart");
elif test -x "$WB_SYS_CONF_DIR/autostart";
then
    WB_AUTOSTART=$(shell_quote "$WB_SYS_CONF_DIR/autostart")
fi

# And the XDG autostart script
if command -v xdg-autostart >/dev/null 2>&1;
then
    # Probably what you want instead of my simple shell script.
    # https://gitlab.com/somini/xdg-autostart/
    WB_XDG_AUTOSTART="xdg-autostart"
elif test -x "$WB_USER_CONF_DIR/xdg-autostart";
then
    WB_XDG_AUTOSTART=$(shell_quote "$WB_USER_CONF_DIR/xdg-autostart");
elif test -x "$WB_SYS_CONF_DIR/xdg-autostart";
then
    WB_XDG_AUTOSTART=$(shell_quote "$WB_SYS_CONF_DIR/xdg-autostart")
elif test -x "@libexecdir@/openbox-autostart";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    WB_XDG_AUTOSTART="@libexecdir@/openbox-autostart OPENBOX";
fi

if test -f "$WB_USER_CONF_DIR/menu.xml";
then
    WB_MENU_XML=$WB_USER_CONF_DIR/menu.xml
elif test -f "$WB_SYS_CONF_DIR/menu.xml";
then
    WB_MENU_XML=$WB_SYS_CONF_DIR/menu.xml
elif test -f "$OB_USER_CONF_DIR/menu.xml";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    WB_MENU_XML=$OB_USER_CONF_DIR/menu.xml
elif test -f "$OB_SYS_CONF_DIR/menu.xml";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    WB_MENU_XML=$OB_SYS_CONF_DIR/menu.xml;
else
    _ "ERROR: No menu file found." >&2
    exit 1
fi
export WB_MENU_XML

if test -f "$WB_USER_CONF_DIR/rc.xml";
then
    WB_RC_XML=$WB_USER_CONF_DIR/rc.xml
elif test -f "$WB_SYS_CONF_DIR/rc.xml";
then
    WB_RC_XML=$WB_SYS_CONF_DIR/rc.xml
elif test -f "$OB_USER_CONF_DIR/rc.xml";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    WB_RC_XML=$OB_USER_CONF_DIR/rc.xml
elif test -f "$OB_SYS_CONF_DIR/rc.xml";
then
    _ "WARNING: Using files from Openbox. These may not work correctly."
    WB_RC_XML=$OB_SYS_CONF_DIR/rc.xml;
else
    _ "ERROR: No configuration file found." >&2
    exit 1
fi
export WB_RC_XML

# Only start a private session bus when there is none. On systemd systems
# (dbus-user-session) the user bus already exists; a second one would cut
# apps off from portals, notifications and the keyring on the real bus.
if test -z "$DBUS_SESSION_BUS_ADDRESS" && which dbus-launch >/dev/null 2>&1;
then
    DBUS_LAUNCH="dbus-launch --exit-with-session"
fi

export PATH=@bindir@:$PATH

# No need to export these to Waybox
unset TEXTDOMAIN TEXTDOMAINDIR
exec $DBUS_LAUNCH @libexecdir@/waybox --startup "${WB_AUTOSTART:-true}; ${WB_XDG_AUTOSTART:-true}" "$@"
