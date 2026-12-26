/*
 * craft-judge.c: small judgments from a decision model (0.97)
 *
 * TypeSafe's Jev, or a model on a local Ollama, answers typed questions
 * about a text: yes or no, or which of several.  The one asking decides in
 * code what follows from the answers.  Requests go out only when
 * craft_judge_ask_async() is called; a call that fails is an error, never an
 * answer.  Without ai-glib (AI=0) there is no model to ask, and
 * craft_judge_new() says so.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"

#include <string.h>

#ifdef CRAFT_HAVE_AI
#include <ai-glib.h>
#endif

typedef struct
{
	gchar   *label;        /* (nullable): what was chosen */
	gdouble  probability;
} Answer;

struct _CraftJudge
{
	GObject            parent_instance;
	gchar             *state;
	GHashTable        *questions;   /* id → GStrv of labels, empty for a yes or no */
	GHashTable        *answers;     /* id → Answer */
	guint              asked;
	CraftJudgeStandIn  stand_in;
	gpointer           stand_in_data;
#ifdef CRAFT_HAVE_AI
	AiDecider         *decider;     /* (nullable) */
	AiDecisionRequest *request;     /* (nullable) */
#endif
};

G_DEFINE_FINAL_TYPE(CraftJudge, craft_judge, G_TYPE_OBJECT)

static void
answer_free(
	gpointer data
){
	Answer *a = data;

	g_free(a->label);
	g_free(a);
}

static void
craft_judge_finalize(
	GObject *object
){
	CraftJudge *self = CRAFT_JUDGE(object);

	g_free(self->state);
	g_hash_table_unref(self->questions);
	g_hash_table_unref(self->answers);
#ifdef CRAFT_HAVE_AI
	g_clear_object(&self->decider);
	g_clear_object(&self->request);
#endif
	G_OBJECT_CLASS(craft_judge_parent_class)->finalize(object);
}

static void
craft_judge_class_init(
	CraftJudgeClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = craft_judge_finalize;
}

static void
craft_judge_init(
	CraftJudge *self
){
	self->questions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_strfreev);
	self->answers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, answer_free);
}

/**
 * craft_judge_new:
 * @provider: "typesafe" (Jev; its key from the environment's
 *   TYPESAFE_API_KEY), "ollama", or "none" for one that only a stand-in
 *   answers
 * @model: (nullable): the model, "" or %NULL for the provider's own choice
 * @error: return location
 *
 * Nothing is sent until craft_judge_ask_async().
 *
 * Returns: (transfer full) (nullable): a judge, or %NULL with @error when
 *   there is no key or no such provider
 */
CraftJudge *
craft_judge_new(
	const gchar *provider,
	const gchar *model,
	GError     **error
){
	g_autoptr(CraftJudge) self = NULL;

	g_return_val_if_fail(provider != NULL, NULL);

	self = g_object_new(CRAFT_TYPE_JUDGE, NULL);
	if (g_strcmp0(provider, "none") == 0)
		return g_steal_pointer(&self);
#ifdef CRAFT_HAVE_AI
	if (g_strcmp0(provider, "typesafe") == 0)
	{
		const gchar *key = g_getenv("TYPESAFE_API_KEY");

		if (key == NULL || *key == '\0')
		{
			g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "Jev needs a key: set TYPESAFE_API_KEY in the environment");
			return NULL;
		}
		self->decider = AI_DECIDER(ai_typesafe_client_new());
		if (model != NULL && *model != '\0')
			g_object_set(self->decider, "model", model, NULL);
		g_object_set(self->decider, "timeout-ms", 15000u, NULL);
		return g_steal_pointer(&self);
	}
	if (g_strcmp0(provider, "ollama") == 0)
	{
		{
			GObject *made = ai_provider_factory_new_decider("ollama", NULL, error);

			self->decider = (made != NULL) ? AI_DECIDER(made) : NULL;
		}
		if (self->decider == NULL)
			return NULL;
		if (model != NULL && *model != '\0')
			g_object_set(self->decider, "decision-model", model, NULL);
		return g_steal_pointer(&self);
	}
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_INVALID_ARGUMENT, "no decision model is called \"%s\" (typesafe, ollama or none)", provider);
#else
	(void)model;
	g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "this librecraft was built without AI (AI=0)");
#endif
	return NULL;
}

/**
 * craft_judge_set_stand_in:
 * @self: a judge
 * @func: (nullable) (scope forever): who answers instead of the model
 * @user_data: (closure): for @func
 */
void
craft_judge_set_stand_in(
	CraftJudge       *self,
	CraftJudgeStandIn func,
	gpointer          user_data
){
	g_return_if_fail(CRAFT_IS_JUDGE(self));
	self->stand_in = func;
	self->stand_in_data = user_data;
}

/**
 * craft_judge_begin:
 * @self: a judge
 * @state: what the questions to come are about
 *
 * Begins a request; the last one's questions and answers are forgotten.
 */
void
craft_judge_begin(
	CraftJudge  *self,
	const gchar *state
){
	g_return_if_fail(CRAFT_IS_JUDGE(self));
	g_return_if_fail(state != NULL);
	g_free(self->state);
	self->state = g_strdup(state);
	g_hash_table_remove_all(self->questions);
	g_hash_table_remove_all(self->answers);
#ifdef CRAFT_HAVE_AI
	g_clear_object(&self->request);
	self->request = ai_decision_request_new(state);
#endif
}

/**
 * craft_judge_add_noul:
 * @self: a judge
 * @id: the question's name
 * @question: asked so that yes means yes
 * @yes: what is so when the answer is yes
 * @no: what is so when it is no
 * @error: return location
 *
 * Returns: whether the question is a proper one
 */
gboolean
craft_judge_add_noul(
	CraftJudge  *self,
	const gchar *id,
	const gchar *question,
	const gchar *yes,
	const gchar *no,
	GError     **error
){
	g_return_val_if_fail(CRAFT_IS_JUDGE(self) && self->state != NULL, FALSE);
#ifdef CRAFT_HAVE_AI
	if (!ai_decision_request_add_noul(self->request, id, question, yes, no, error))
		return FALSE;
#else
	(void)question;
	(void)yes;
	(void)no;
	(void)error;
#endif
	g_hash_table_replace(self->questions, g_strdup(id), g_new0(gchar *, 1));
	return TRUE;
}

/**
 * craft_judge_add_choice:
 * @self: a judge
 * @id: the question's name
 * @question: the question
 * @labels: (array zero-terminated=1): what there is to choose from
 * @descriptions: (array zero-terminated=1) (nullable): what each means
 * @error: return location
 *
 * One of them is always chosen: ask beside it, with craft_judge_add_noul(),
 * whether any fits.
 *
 * Returns: whether the question is a proper one
 */
gboolean
craft_judge_add_choice(
	CraftJudge          *self,
	const gchar         *id,
	const gchar         *question,
	const gchar * const *labels,
	const gchar * const *descriptions,
	GError             **error
){
	g_return_val_if_fail(CRAFT_IS_JUDGE(self) && self->state != NULL, FALSE);
	g_return_val_if_fail(labels != NULL && labels[0] != NULL, FALSE);
#ifdef CRAFT_HAVE_AI
	if (!ai_decision_request_add_choice(self->request, id, question, labels, descriptions, error))
		return FALSE;
#else
	(void)question;
	(void)descriptions;
	(void)error;
#endif
	g_hash_table_replace(self->questions, g_strdup(id), g_strdupv((gchar **)labels));
	return TRUE;
}

static void
answer(
	CraftJudge  *self,
	const gchar *id,
	const gchar *label,
	gdouble      probability
){
	Answer *a = g_new0(Answer, 1);

	a->label = g_strdup(label);
	a->probability = CLAMP(probability, 0.0, 1.0);
	g_hash_table_replace(self->answers, g_strdup(id), a);
}

#ifdef CRAFT_HAVE_AI
static void
on_decided(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	CraftJudge *self = g_task_get_source_object(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(AiDecisionResponse) got = ai_decider_decide_finish(AI_DECIDER(source), result, &error);
	GHashTableIter iter;
	gpointer id;
	gpointer labels;

	if (got == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	/* (a request begun meanwhile has other questions: these answers are not its own) */
	if (g_task_get_task_data(task) != self->request)
	{
		g_task_return_new_error(task, CRAFT_ERROR, CRAFT_ERROR_FAILED, "something else was asked meanwhile");
		return;
	}
	g_hash_table_iter_init(&iter, self->questions);
	while (g_hash_table_iter_next(&iter, &id, &labels))
	{
		if (*(gchar **)labels == NULL)
			answer(self, id, NULL, ai_decision_response_get_probability(got, id, NULL));
		else
		{
			const gchar *label = ai_decision_response_get_choice(got, id);

			answer(self, id, label, (label != NULL) ? ai_decision_response_get_probability(got, id, label) : 0.0);
		}
	}
	g_task_return_boolean(task, TRUE);
}
#endif

/**
 * craft_judge_ask_async:
 * @self: a judge with a request begun and questions added
 * @cancellable: (nullable): a cancellable
 * @callback: (scope async): called on the thread's main context
 * @user_data: (closure): for @callback
 *
 * Sends the request.
 */
void
craft_judge_ask_async(
	CraftJudge         *self,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(CRAFT_IS_JUDGE(self) && self->state != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	self->asked++;
	if (self->stand_in != NULL)
	{
		GHashTableIter iter;
		gpointer id;
		gpointer labels;

		g_hash_table_iter_init(&iter, self->questions);
		while (g_hash_table_iter_next(&iter, &id, &labels))
		{
			gdouble p = 0.0;
			const gchar *label = self->stand_in(self->state, id, (*(gchar **)labels != NULL) ? (const gchar * const *)labels : NULL, &p,
			                                    self->stand_in_data);

			answer(self, id, label, p);
		}
		g_task_return_boolean(task, TRUE);
		return;
	}
#ifdef CRAFT_HAVE_AI
	if (self->decider != NULL)
	{
		g_task_set_task_data(task, g_object_ref(self->request), g_object_unref);
		ai_decider_decide_async(self->decider, self->request, cancellable, on_decided, g_steal_pointer(&task));
		return;
	}
#endif
	g_task_return_new_error(task, CRAFT_ERROR, CRAFT_ERROR_CONFIG, "no decision model is set up");
}

/**
 * craft_judge_ask_finish:
 * @self: a judge
 * @result: from the callback
 * @error: return location
 *
 * Returns: whether the answers are there; %FALSE is no answer at all, not
 *   a "no"
 */
gboolean
craft_judge_ask_finish(
	CraftJudge   *self,
	GAsyncResult *result,
	GError      **error
){
	g_return_val_if_fail(CRAFT_IS_JUDGE(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * craft_judge_get_probability:
 * @self: a judge that has answered
 * @id: a question's name
 *
 * Returns: how likely yes is, or the label chosen; 0 for an unknown @id
 */
gdouble
craft_judge_get_probability(
	CraftJudge  *self,
	const gchar *id
){
	const Answer *a;

	g_return_val_if_fail(CRAFT_IS_JUDGE(self), 0.0);
	a = g_hash_table_lookup(self->answers, id);
	return (a != NULL) ? a->probability : 0.0;
}

/**
 * craft_judge_get_choice:
 * @self: a judge that has answered
 * @id: a choice's name
 *
 * Returns: (transfer none) (nullable): the label chosen
 */
const gchar *
craft_judge_get_choice(
	CraftJudge  *self,
	const gchar *id
){
	const Answer *a;

	g_return_val_if_fail(CRAFT_IS_JUDGE(self), NULL);
	a = g_hash_table_lookup(self->answers, id);
	return (a != NULL) ? a->label : NULL;
}

/**
 * craft_judge_get_asked:
 * @self: a judge
 *
 * Returns: how many requests it has sent
 */
guint
craft_judge_get_asked(
	CraftJudge *self
){
	g_return_val_if_fail(CRAFT_IS_JUDGE(self), 0);
	return self->asked;
}
