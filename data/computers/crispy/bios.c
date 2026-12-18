/* bios.c - the shell of native (crispy) librecraft computers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Compiled by the server when a native computer boots.  It reads a line
 * from the keyboard (char, key and paste events) and runs one command:
 *
 *   help                     this list
 *   ls [DIR]                 list a directory
 *   cat FILE                 show a file
 *   write FILE TEXT...       replace a file with TEXT
 *   append FILE TEXT...      add TEXT and a newline to a file
 *   rm PATH                  delete a file or directory
 *   mkdir DIR                make a directory
 *   run FILE.c               compile and run a program
 *   peripherals              what is next to the computer
 *   call SIDE METHOD [ARGS]  call a peripheral (ARGS as GVariant text)
 *   id | clock | clear | reboot | shutdown
 *
 * If /startup.c exists it runs first.
 */

#include <craft-native.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LINE_MAX_LEN (256)

static const CraftNative *api;

/* writes @text on the terminal, wrapping at the edge and at newlines */
static void
print(
	const char *text
){
	char line[CRAFT_NATIVE_TERM_WIDTH + 1];
	int x;
	int y;
	size_t n;

	while (*text != '\0')
	{
		api->get_cursor(api->ctx, &x, &y);
		n = 0;
		while (text[n] != '\0' && text[n] != '\n' && x + (int)n <= CRAFT_NATIVE_TERM_WIDTH)
			n++;
		memcpy(line, text, n);
		line[n] = '\0';
		api->write(api->ctx, line);
		text += n;
		if (*text == '\n' || x + (int)n > CRAFT_NATIVE_TERM_WIDTH)
		{
			if (*text == '\n')
				text++;
			if (y >= CRAFT_NATIVE_TERM_HEIGHT)
			{
				api->scroll(api->ctx, 1);
				api->set_cursor(api->ctx, 1, CRAFT_NATIVE_TERM_HEIGHT);
			}
			else
			{
				api->set_cursor(api->ctx, 1, y + 1);
			}
		}
	}
}

static void
println(
	const char *text
){
	print(text);
	print("\n");
}

static void
print_error(
	const char *what
){
	char buf[600];

	snprintf(buf, sizeof(buf), "%s: %s", what, api->last_error(api->ctx));
	println(buf);
}

/*
 * read_line:
 *
 * Reads a line into @buf from char/key/paste events, echoing it.
 * Returns -1 when the computer stops.
 */
static int
read_line(
	char   *buf,
	size_t  size
){
	char name[32];
	char args[LINE_MAX_LEN * 4];
	size_t len = 0;
	int x;
	int y;

	buf[0] = '\0';
	for (;;)
	{
		if (api->pull_event(api->ctx, NULL, name, sizeof(name), args, sizeof(args)) != 0)
			return -1;
		if (strcmp(name, "terminate") == 0)
			return -1;
		if ((strcmp(name, "char") == 0 || strcmp(name, "paste") == 0) && len + strlen(args) < size)
		{
			memcpy(buf + len, args, strlen(args) + 1);
			len += strlen(args);
			print(args);
		}
		else if (strcmp(name, "key") == 0 && strcmp(args, "enter") == 0)
		{
			print("\n");
			return 0;
		}
		else if (strcmp(name, "key") == 0 && strcmp(args, "backspace") == 0 && len > 0)
		{
			len--;
			buf[len] = '\0';
			api->get_cursor(api->ctx, &x, &y);
			if (x > 1)
			{
				api->set_cursor(api->ctx, x - 1, y);
				api->write(api->ctx, " ");
				api->set_cursor(api->ctx, x - 1, y);
			}
		}
	}
}

/* the next space-separated word of *@p (NUL-terminated in place), or NULL */
static char *
word(
	char **p
){
	char *start;

	while (**p == ' ')
		(*p)++;
	if (**p == '\0')
		return NULL;
	start = *p;
	while (**p != '\0' && **p != ' ')
		(*p)++;
	if (**p == ' ')
		*(*p)++ = '\0';
	return start;
}

static void
run_program(
	const char *path
){
	char buf[64];
	int code = api->run(api->ctx, path);

	if (code < 0)
	{
		print_error(path);
		return;
	}
	if (code != 0)
	{
		snprintf(buf, sizeof(buf), "exited with %d", code);
		println(buf);
	}
}

/* runs one command line; returns -1 to leave the shell */
static int
command(
	char *line
){
	char *p = line;
	char *cmd = word(&p);
	char *arg;
	char *data = NULL;
	size_t len = 0;
	char buf[128];

	if (cmd == NULL)
		return 0;
	if (strcmp(cmd, "help") == 0)
	{
		println("ls cat write append rm mkdir run peripherals");
		println("call SIDE METHOD [ARGS] id clock clear reboot shutdown");
	}
	else if (strcmp(cmd, "ls") == 0)
	{
		arg = word(&p);
		if (api->list(api->ctx, arg != NULL ? arg : "", &data) != 0)
			print_error("ls");
		else
			print(data);
	}
	else if (strcmp(cmd, "cat") == 0 && (arg = word(&p)) != NULL)
	{
		if (api->read_file(api->ctx, arg, &data, &len) != 0)
			print_error(arg);
		else
		{
			print(data);
			if (len > 0 && data[len - 1] != '\n')
				print("\n");
		}
	}
	else if ((strcmp(cmd, "write") == 0 || strcmp(cmd, "append") == 0) && (arg = word(&p)) != NULL)
	{
		int append = (strcmp(cmd, "append") == 0);
		size_t n = strlen(p);

		/* append writes a line; write leaves the text as typed */
		if (api->write_file(api->ctx, arg, p, n, append) != 0 ||
		    (append && api->write_file(api->ctx, arg, "\n", 1, 1) != 0))
			print_error(arg);
	}
	else if (strcmp(cmd, "rm") == 0 && (arg = word(&p)) != NULL)
	{
		if (api->remove(api->ctx, arg) != 0)
			print_error(arg);
	}
	else if (strcmp(cmd, "mkdir") == 0 && (arg = word(&p)) != NULL)
	{
		if (api->make_dir(api->ctx, arg) != 0)
			print_error(arg);
	}
	else if (strcmp(cmd, "run") == 0 && (arg = word(&p)) != NULL)
	{
		run_program(arg);
	}
	else if (strcmp(cmd, "peripherals") == 0)
	{
		if (api->peripheral_names(api->ctx, &data) != 0)
			print_error("peripherals");
		else
			print(*data != '\0' ? data : "none\n");
	}
	else if (strcmp(cmd, "call") == 0)
	{
		char *side = word(&p);
		char *method = word(&p);

		if (side == NULL || method == NULL)
			println("call SIDE METHOD [ARGS]");
		else if (api->peripheral_call(api->ctx, side, method, p, &data) != 0)
			print_error(method);
		else
			println(data);
	}
	else if (strcmp(cmd, "id") == 0)
	{
		snprintf(buf, sizeof(buf), "%08x", api->id(api->ctx));
		println(buf);
	}
	else if (strcmp(cmd, "clock") == 0)
	{
		snprintf(buf, sizeof(buf), "%.2f", api->clock(api->ctx));
		println(buf);
	}
	else if (strcmp(cmd, "clear") == 0)
	{
		api->clear(api->ctx, 0);
		api->set_cursor(api->ctx, 1, 1);
	}
	else if (strcmp(cmd, "reboot") == 0 || strcmp(cmd, "shutdown") == 0)
	{
		api->shutdown(api->ctx, strcmp(cmd, "reboot") == 0);
		return -1;
	}
	else
	{
		println("unknown command; try help");
	}
	api->release(data);
	return 0;
}

int
craft_native_main(
	const CraftNative *native
){
	char line[LINE_MAX_LEN];

	api = native;
	if (api->abi != CRAFT_NATIVE_ABI)
		return 1;
	println("librecraft native shell (crispy)");
	if (api->exists(api->ctx, "startup.c") == 1)
		run_program("startup.c");
	for (;;)
	{
		print("> ");
		if (read_line(line, sizeof(line)) != 0)
			return 0;
		if (command(line) != 0)
			return 0;
	}
}
