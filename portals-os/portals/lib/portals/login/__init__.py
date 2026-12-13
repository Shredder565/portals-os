"""portals-login: the Portals sign-in screen (display manager).

Pieces (each a module here):

  daemon    root service on the seat's first VT: starts the greeter, asks a
            worker to check passwords, starts the user's session, shows the
            greeter again after sign-out, falls back to a text login.
  worker    one root helper process per greeter run or per sign-in: talks to
            PAM (pam.py) and runs the greeter compositor or the user session
            with dropped privileges (session.py). Each lives in the logind
            session it opens, so the daemon itself never does.
  greeter   the unprivileged PySide6/QML sign-in screen (runs as the
            portals-login system user inside a Wayland compositor).
  protocol  JSON lines between greeter <-> daemon <-> worker.
  config    /etc/portals/login.conf, autologin decision.
  users     user list, account pictures, Wayland sessions.
"""
