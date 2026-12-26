/*
 * craft-judge.h: small judgments from a decision model (0.97)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef CRAFT_JUDGE_H
#define CRAFT_JUDGE_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define CRAFT_TYPE_JUDGE (craft_judge_get_type())
G_DECLARE_FINAL_TYPE(CraftJudge, craft_judge, CRAFT, JUDGE, GObject)

/**
 * CraftJudgeStandIn:
 * @state: what the questions are about
 * @id: a question's name
 * @labels: (nullable) (array zero-terminated=1): a choice's labels, %NULL
 *   for a yes or no
 * @probability: (out): how sure: of the label, or of yes
 * @user_data: (closure): what it was set with
 *
 * Answers in place of a model, for tests.
 *
 * Returns: (transfer none) (nullable): the label chosen
 */
typedef const gchar *(*CraftJudgeStandIn)(const gchar         *state,
                                          const gchar         *id,
                                          const gchar * const *labels,
                                          gdouble             *probability,
                                          gpointer             user_data);

CraftJudge *
craft_judge_new(
	const gchar *provider,
	const gchar *model,
	GError     **error
);

void
craft_judge_set_stand_in(
	CraftJudge       *self,
	CraftJudgeStandIn func,
	gpointer          user_data
);

void
craft_judge_begin(
	CraftJudge  *self,
	const gchar *state
);

gboolean
craft_judge_add_noul(
	CraftJudge  *self,
	const gchar *id,
	const gchar *question,
	const gchar *yes,
	const gchar *no,
	GError     **error
);

gboolean
craft_judge_add_choice(
	CraftJudge          *self,
	const gchar         *id,
	const gchar         *question,
	const gchar * const *labels,
	const gchar * const *descriptions,
	GError             **error
);

void
craft_judge_ask_async(
	CraftJudge         *self,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
);

gboolean
craft_judge_ask_finish(
	CraftJudge   *self,
	GAsyncResult *result,
	GError      **error
);

gdouble
craft_judge_get_probability(
	CraftJudge  *self,
	const gchar *id
);

const gchar *
craft_judge_get_choice(
	CraftJudge  *self,
	const gchar *id
);

guint
craft_judge_get_asked(
	CraftJudge *self
);

G_END_DECLS

#endif /* CRAFT_JUDGE_H */
