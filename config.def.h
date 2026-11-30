/* default command to execute if non is given and $ABDUCO_CMD is unset */
#define ABDUCO_CMD "dvtm"
/* default detach key, can be overriden at run time using -e option */
static char KEY_DETACH = CTRL('\\');
/* redraw key to send a SIGWINCH signal to underlying process
 * (set to 0 to disable the redraw key) */
static char KEY_REDRAW = 0;
/* focus key to become the primary client controlling terminal size */
static char KEY_FOCUS = CTRL(']');
/* restart key to restart the process without disconnecting clients
 * (set to 0 to disable the restart key) */
static char KEY_RESTART = 0x1e; /* Ctrl+^ */
/* reflow key to repaint the history at the current width now, in sessions
 * created with -R (set to 0 to disable the reflow key) */
static char KEY_REFLOW = 0;
/* -R tall repaint: timing and limits */
#define REFLOW_SETTLE_MS  150   /* wait this long after the last resize */
#define REFLOW_FIRST_MS   500   /* how long to wait for the repaint to start */
#define REFLOW_QUIET_MS   80    /* repaint is done after this much silence */
#define REFLOW_TIMEOUT_MS 1500  /* give up and restore the size after this */
#define REFLOW_MAX_BYTES  (8 << 20)
/* Where to place the "abduco" directory storing all session socket files.
 * The first directory to succeed is used. */
static struct Dir {
	char *path;    /* fixed (absolute) path to a directory */
	char *env;     /* environment variable to use if (set) */
	bool personal; /* if false a user owned sub directory will be created */
} socket_dirs[] = {
	{ .env  = "ABDUCO_SOCKET_DIR", false },
	{ .env  = "HOME",              true  },
	{ .env  = "TMPDIR",            false },
	{ .path = "/tmp",              false },
};
