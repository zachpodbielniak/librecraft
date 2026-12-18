/* craft-native.h - the API of native (crispy) librecraft computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A native computer program is one C file in the computer's folder.  The
 * server compiles it with crispy (gcc) and calls its entry point:
 *
 *     #include <craft-native.h>
 *
 *     int
 *     craft_native_main(
 *         const CraftNative *api
 *     ){
 *         api->write(api->ctx, "hello");
 *         return 0;
 *     }
 *
 * The program runs on a thread of its own, with the server's full
 * privileges: there is no sandbox.  Servers enable native computers only
 * for players they trust with their machine.  Everything a program does
 * in the game goes through @api; each call waits for the computer's next
 * turn on its region's tick, so a call takes up to a tick.
 *
 * Strings are UTF-8.  Calls that return memory hand back buffers the
 * program frees with api->release().  Calls returning int give 0 on
 * success and -1 on failure, with api->last_error() saying why.
 */

#ifndef CRAFT_NATIVE_H
#define CRAFT_NATIVE_H

#include <stddef.h>

/* the version of this structure; a program built for another is refused */
#define CRAFT_NATIVE_ABI (1)

/* the terminal's size */
#define CRAFT_NATIVE_TERM_WIDTH  (51)
#define CRAFT_NATIVE_TERM_HEIGHT (19)

typedef struct CraftNative CraftNative;

struct CraftNative
{
	int    abi;
	void  *ctx;

	/* the terminal: the cursor is 1-based, text past the right edge is cut */
	void   (*write)            (void *ctx, const char *text);
	void   (*clear)            (void *ctx, int line_only);
	void   (*set_cursor)       (void *ctx, int x, int y);
	void   (*get_cursor)       (void *ctx, int *x, int *y);
	void   (*scroll)           (void *ctx, int lines);

	/*
	 * Waits for the next event (only events named @filter when it is not
	 * NULL; "terminate" always comes through).  @name gets the event's
	 * name, @args its arguments as text separated by tabs.  Returns -1
	 * when the computer is stopping: the program must return then.
	 */
	int    (*pull_event)       (void *ctx, const char *filter, char *name, size_t name_len,
	                            char *args, size_t args_len);
	int    (*queue_event)      (void *ctx, const char *name, const char *arg);

	/* files: the computer's folder, rom/ (read only) and shared/ (if granted) */
	int    (*read_file)        (void *ctx, const char *path, char **data, size_t *len);
	int    (*write_file)       (void *ctx, const char *path, const char *data, size_t len, int append);
	int    (*list)             (void *ctx, const char *path, char **names);   /* one per line */
	int    (*remove)           (void *ctx, const char *path);
	int    (*make_dir)         (void *ctx, const char *path);
	int    (*exists)           (void *ctx, const char *path);    /* 0 none, 1 file, 2 directory */
	long   (*free_space)       (void *ctx, const char *path);

	/*
	 * Peripherals: the blocks next to the computer.  Arguments and results
	 * are GVariant text ("true", "('iron_ore', 3)"); methods are those of
	 * the Lua API (getInfo, isEnabled, setEnabled, getItems).
	 */
	int    (*peripheral_names) (void *ctx, char **names);         /* "side kind" per line */
	int    (*peripheral_call)  (void *ctx, const char *side, const char *method, const char *args,
	                            char **result);

	/* time and power */
	unsigned int (*start_timer) (void *ctx, double seconds);
	double (*clock)            (void *ctx);
	unsigned int (*id)         (void *ctx);
	void   (*shutdown)         (void *ctx, int reboot);

	/* compiles and runs another program from the computer's files */
	int    (*run)              (void *ctx, const char *path);

	const char *(*last_error)  (void *ctx);
	void   (*release)          (void *memory);
};

/* the entry point every native program defines */
int craft_native_main (const CraftNative *api);

#endif /* CRAFT_NATIVE_H */
