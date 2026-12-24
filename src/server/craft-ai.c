/* craft-ai.c - AI in the game's computers: the server's side (0.86)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Answers come from a command line agent (Claude Code, Grok Build) that
 * ai-glib runs on the server's machine.  Such a program normally has a
 * shell and reads and writes files there.  In the game it must have
 * neither: whoever types into a computer, or writes on a sign the AI reads,
 * would otherwise reach the server's machine through it.  So only programs
 * that can give their own tools up are ever started
 * (AiCliClient:confine-tools), and that is asked of the library, not
 * kept in a list here.
 */
#include "librecraft.h"

#ifdef CRAFT_HAVE_AI
#include <ai-glib.h>
#endif

/**
 * craft_ai_is_built_in:
 *
 * Returns: whether this build has AI at all (`make AI=0` has not)
 */
gboolean
craft_ai_is_built_in(void)
{
#ifdef CRAFT_HAVE_AI
	return TRUE;
#else
	return FALSE;
#endif
}

#ifdef CRAFT_HAVE_AI
/* a client for the program data/ai.yaml calls @provider; %NULL for others */
static AiCliClient *
client_for(
	const gchar *provider
){
	if (g_strcmp0(provider, "claude-code") == 0)
		return AI_CLI_CLIENT(ai_claude_code_client_new());
	if (g_strcmp0(provider, "grok-build") == 0)
		return AI_CLI_CLIENT(ai_grok_build_client_new());
	if (g_strcmp0(provider, "codex-cli") == 0)
		return AI_CLI_CLIENT(ai_codex_cli_client_new());
	return NULL;
}
#endif

/**
 * craft_ai_check_provider:
 * @provider: a tier's provider
 * @error: return location for a #GError with the reason, for a person
 *
 * Fix: CWE-250 - whether a program may answer: only one that can be run
 * without its own shell, files and web.
 *
 * Returns: whether it may
 */
gboolean
craft_ai_check_provider(
	const gchar  *provider,
	GError      **error
){
#ifdef CRAFT_HAVE_AI
	g_autoptr(AiCliClient) client = client_for(provider);

	if (client == NULL)
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "there is no AI provider \"%s\": claude-code or grok-build", provider);
		return FALSE;
	}
	if (!ai_cli_client_can_confine_tools(client))
	{
		const gchar *why = ai_cli_client_get_confine_tools_refusal(client);

		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_DENIED, "%s cannot be used in the game: %s", provider,
		            why != NULL ? why : "it keeps its own shell and files");
		return FALSE;
	}
	return TRUE;
#else
	(void)provider;
	g_set_error_literal(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "this librecraft was built without AI (AI=0)");
	return FALSE;
#endif
}
