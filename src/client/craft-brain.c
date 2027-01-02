/*
 * craft-brain.c: an agent that plays by itself (0.97)
 *
 * The decisions are code: a table of priorities (craft_brain_decide()) says
 * what comes next, and craft_recipe_index_plan() what a thing is made of.  A
 * decision model (CraftJudge: TypeSafe's Jev, or one on a local Ollama)
 * gives only the judgments that need a reader: what a step of the guide asks
 * for, and which of the things it names is meant.  Without a model a list of
 * words does that, less well.
 *
 * It acts through the control surface's own tools (craft-control.c), so it
 * plays with the keys and the mouse like anyone, and what it cannot do a
 * player cannot either.  Everything it does and how it went is in its
 * journal.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft-client.h"
#include "craft-client-private.h"
#include "craft-control-private.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define KEPT_LINES   (3000)
#define SPENT        (30)                    /* blocks its pickaxes still break: then they are as good as gone */
#define HUNGRY       (12.0)                  /* with nothing to eat it looks for some from here on */
#define FAMISHED     (3.0)                   /* ... and does not wait for the morning */
#define HUNGRY_BELOW (10.0)                  /* ... and leaves a mine for it */
#define LARDER       (12)                    /* points of food carried: enough not to hunt what it passes */
#define SMELT_SECONDS (10.0)                 /* a piece, in a furnace */
#define RESTS        (90 * G_USEC_PER_SEC)   /* what failed is left alone this long */
#define SPOILT_REACH (72.0)   /* how far round such a place it does not dig down again */
#define MOST_NAMES   (24u)                   /* things a step may be about, as asked */
#define SAME_DEATH   (30 * 60 * (gint64)G_USEC_PER_SEC) /* dead again there, and nothing fetched since: what lies there may lie */
#define GUN_SEES     (30.0)                  /* blocks from which somebody with a gun is a danger (0.122) */
#define OWN_FAR      (3000.0)                /* blocks it goes back to a machine of its own (0.115) */
#define GROUNDS      (24u)                   /* places with animals it remembers */
#define GROUND_WIDE  (40.0)                  /* blocks across one of them */
#define AIR_BAD      (0.33)                  /* so much of the fumes that harm: a head aches from there */
#define ENGINE_WAY   (200.0)                 /* as far as it goes back for a generator */
#define HURT         (10.0)                  /* this badly hurt, it eats up to where one heals */
#define FLEES_AT     (8.0)                   /* this badly hurt, it leaves a fight (0.106) */
#define BLEEDING     (9.0)                   /* this badly hurt it does nothing but heal, */
#define MENDED       (15.0)                  /* ... up to here */
#define AIR_GOES     (0.6)                   /* with less of its air left it goes up before all else */
#define FETCH_LEGS   (14)                    /* legs towards what it lost, and then it may lie there */
#define STARVING     (6.0)                   /* with nothing to eat, nothing else is done from here on */
#define MOST_HUNTS   (24u)                   /* ... for so many legs */
#define RUBBER_WANTED (3)                   /* pieces of rubber: a robot's chassis */
#define FAR_ENOUGH   (34.0)                  /* blocks a wander goes */
#define WAY_NEARER   (20.0)                  /* blocks a leg of a long way has to bring it nearer */
#define WAY_LEG      (70.0)                  /* blocks it goes to the side, round what is in the way */
#define WAY_ROUNDS   (4u)                    /* one leg to one side, two to the other, four, eight; then anew */
#define STASHED_AT_ONCE (8u)                 /* stacks it puts into a cabinet in one go */

/* how many plants it grows at once of what it needs */
#define PLOTS (6)

struct _CraftBrain
{
	CraftControl    *control;     /* (unowned) */
	gboolean         on;
	CraftJudge      *judge;       /* (owned) (nullable) */
	GCancellable    *cancellable; /* (owned) */
	gchar           *no_judge;    /* (owned) (nullable): why there is none */
	/* the guide's step as last understood */
	gchar           *read;        /* (owned) (nullable): its title and text */
	CraftBrainStep   step;
	gchar           *target;      /* (owned) (nullable): an item's or block's name */
	guint            count;
	gboolean         asking;
	GHashTable      *known;       /* text → Read: every step asked about once */
	/* what it is doing */
	LrgCommandCall  *call;        /* (owned) (nullable) */
	gchar           *doing;       /* (owned) (nullable): the journal's line, half written */
	gchar           *key;         /* (owned) (nullable): what rests when it fails */
	gint64           began;
	gint64           next;        /* not before then */
	gboolean         looting;
	gboolean         emptied;     /* everything was asked for out of the open box (0.128) */
	gint             kept[3];     /* the box that kept what it came for, there was no room */
	guint            kept_n;      /* and how often it went back to it */
	guint            dry;         /* the train it got out of for want of fuel, 0: none (0.121) */
	guint            empty;       /* the vehicle of its own whose tank it saw empty, 0: none (0.121) */
	guint            mounts;      /* and how often it tried to get on */
	gboolean         looked_out;  /* and turned to open ground to set one down */
	gboolean         aboard;      /* it has looked into the cabinets of its train (0.121) */
	gint             study;       /* what it researches at the desk it has open: the node, -1 none (0.97) */
	guint            put;         /* and how many of its samples it has put in */
	guint            lamp_climbs; /* how often it went up to set a lamp down (0.116) */
	gchar           *getting;     /* (owned) (nullable): what it dug for last: that is not thrown away again (0.117) */
	gdouble          mend_health;  /* when it last sat down to heal (0.126) */
	guint            crammed;     /* how often in a row something made did not fit (0.117) */
	gboolean         building;    /* it builds at its refinery: the generators there are in use */
	guint            no_room;     /* something made did not fit and lies at its feet: so many things more are dropped for it */
	guint64          heard;       /* the chat's lines read so far: "No room" is acted on */
	gboolean         box_tried;   /* the act is about a box: this one */
	gint             box[3];
	/* what it remembers */
	GHashTable      *rests;       /* key → gint64 until when */
	GHashTable      *searched;    /* "x y z" */
	GPtrArray       *journal;
	guint            done;
	guint            failed;
	CraftBrainWay    way;         /* the long way it is on */
	gdouble          roam;        /* which way it wanders, degrees */
	guint            rolls;
	gboolean         quenching;   /* it drinks out of a lake until it has enough */
	guint            stashing;    /* so many things it still puts into the open cabinet */
	guint            cooling;     /* times in a row it went to where it is cooler */
	guint            lost;        /* wanders in a row that led nowhere */
	gboolean         hid;         /* it dug in for the night, and is still down there */
	gboolean         led;         /* the guide leads somewhere */
	gboolean         dark;        /* the desk it works at has no power */
	gint             desk[3];     /* where that desk stands */
	gint             engine[3];   /* the generator it set down last (0.102) */
	gboolean         has_engine;
	gboolean         passing;     /* it is after ore beside its tunnel (0.104) */
	guint            engine_goes; /* goes at the way back to it (0.104) */
	gint             cot[3];      /* the bed it slept in last, until that is in its bag again (0.103) */
	gint             kiln[3];     /* the furnace that was filled and left to it (0.105) */
	gboolean         kiln_on;
	gint64           kiln_done;   /* when all of it should be ready */
	guint            kiln_tries;
	guint            kiln_back;   /* ways back to it from far off (0.107) */
	gchar           *kiln_item;
	gint             fire[3];     /* a second one beside it, that has the other half (0.112) */
	gboolean         fire_on;
	gint64           fire_done;
	gchar           *fire_item;
	guint            fire_wants;  /* pieces it is to have */
	gdouble          fire_piece;  /* seconds each takes */
	guint            fire_goes;   /* goes at setting it up */
	gint             shut[3];     /* its desk or furnace that no way led to: one is dug (0.106) */
	gboolean         shut_on;
	guint            shut_tries;
	guint            arm_tries;   /* goes at a sword and armour */
	gboolean         has_cot;
	guint            cot_tries;
	const gchar     *lacks;       /* (nullable) (static): what its power wants yet and is not carried */
	guint            wire_side;   /* which side of it is being wired */
	gint             cans;        /* empty canisters it had when it was last at its refinery (0.113), */
	guint            can_goes;    /* and goes there without one filled */
	gchar           *tap;         /* (owned) (nullable): the button it opened its refinery for */
	gboolean         tapping;
	guint            wire_climbs; /* goes at getting up to it out of a cave (0.112) */
	guint            bad_sides;   /* bits: where that did not go */
	guint            halves;      /* several generators share its coal: half of what it has goes in (0.117): 1 to take it up, 2 to put it down */
	gboolean         stoking;     /* it opened a generator to put coal in */
	gboolean         leftover;    /* a whole stack went into the desk, and only some of it is used */
	gboolean         emptying;    /* it opened the desk to take that back */
	guint            taken;       /* clicks spent on that */
	gint             fed_node;    /* the node whose samples lie in a desk, not all of them yet: -1 none (0.98) */
	guint            fed[8];      /* so many of each */
	gint             fed_desk[3]; /* in this desk */
	guint            dark_for;    /* the node the desk stood still for */
	gint             gate[3];     /* the lowest corner of the portal frame it raises */
	gboolean         gate_set;
	guint            gate_tries;
	gint             gate_theirs[3]; /* a whole one that did not count */
	guint            gate_lit;    /* how often it held the igniter to it */
	guint            foe;         /* whom it went for last */
	/* a machine that works for it (0.97) */
	guint            work_phase;
	gchar           *work;        /* (owned) (nullable) its block */
	gchar           *work_out;    /* (owned) (nullable) what it makes */
	GPtrArray       *work_in;     /* (owned) (nullable) (element-type utf8) */
	guint            work_put;
	guint            work_tries;
	guint            work_taken;
	gboolean         work_got;    /* something came out of it */
	gboolean         pool_known;  /* where the guide's marker showed a lava pool */
	gdouble          seep[2];     /* the oil seep it is on its way to (0.99), */
	gdouble          seep_away;   /* and how far that was when it last set out */
	guint            broken_off;  /* acts in a row an enemy put an end to */
	guint            lowered;     /* ways back to its machines in a row that ended at a drop (0.115) */
	gboolean         climbing;    /* it is about to climb: what that takes is made of what it carries */
	gboolean         works_on;    /* it looks for work below instead of climbing */
	gdouble          pool[2];
	guint            dressed;     /* pieces of armour tried on in a row */
	gboolean         counted;      /* what it sets down now is in @uses already */
	guint            bed_tries;
	guint            pick_tries;
	guint            wood_tries;   /* goes at wood before a way down */
	guint            slow;         /* digs in a row that took too long, and brought something */
	guint            strand_tries; /* goes up without getting higher, stranded */
	gdouble          strand_y;
	GArray          *trail;       /* (owned) (element-type gdouble) triples: the way it came down, from the open (0.97) */
	gdouble          trail_goal[3]; /* where along it it last set out for */
	guint            trail_fails; /* and how often in a row it did not get there */
	gboolean         homeward;    /* it goes back along it */
	guint            climb_kit;   /* goes at a pickaxe to climb out with */
	guint            kiln_kit;    /* goes at a pickaxe to get back to its furnace with (0.118) */
	gboolean         kiln_shut;   /* no open way leads back to it (0.118) */
	gdouble          threw_at[2]; /* where it threw rubble away last */
	guint            threw;       /* and how many times there */
	gdouble          pool_away;   /* how far it was when it last set out for it */
	gdouble          work_seconds;
	gboolean         work_dark;
	gboolean         work_cold;   /* it burns something, and has nothing to burn */
	gchar           *work_tool;   /* (owned) (nullable) the mould lent to it */
	guint            kit;         /* tries to get what a mine wants */
	gboolean         bench_shut;  /* its bench could not be packed up: the furnace stood before it (0.116) */
	gboolean         unblocks;    /* the furnace before its bench goes first */
	gboolean         bench_used;  /* something was made since it packed its bench up last (0.115) */
	guint            fresh_goes;  /* goes at a pickaxe before the last is worn out (0.114) */
	GHashTable      *wrong;       /* (owned) (element-type utf8): what the step was taken for and does not want */
	gchar           *wrong_for;   /* (owned) (nullable): that step */
	guint            uses;        /* how often what the step names was used, and it still waits */
	gint             works[CRAFT_BRAIN_WORKS][3]; /* the cracker, the chemical plant and what joins them: where each goes (0.117) */
	gboolean         works_set;
	gint             works_bad[8][2]; /* cells it could put nothing in */
	guint            works_n_bad;
	guint            works_stage; /* which part of it was being built when it was last there */
	gboolean         works_rubber; /* rubber is wanted of it, else plastic */
	guint            works_goes;  /* looks into the plant without rubber in it */
	guint            works_tries; /* pieces of it that did not go where they belong, in a row */
	gboolean         works_fed;   /* it had sulfur and coal for it */
	gboolean         hemmed;      /* its own machines were in the way just now (0.119) */
	gboolean         works_sour;  /* there is sulfur in the plant (0.118) */
	gboolean         works_seen;  /* it has looked into it since the start */
	guint            works_trips; /* walks back to it that did not get there */
	gdouble          works_away;  /* and how far it was at the last of them */
	gboolean         planting;    /* it opened the chemical plant */
	gint             well[3];     /* where the pumpjack it set up stands (0.100) */
	gboolean         has_well;
	guint            rig_tries;   /* legs back to it in a row */
	gdouble          no_site[2];  /* a marker with nowhere to stand one: a lake, a cliff */
	guint            mined;       /* legs dug towards an ore out of sight */
	guint            mine_failed; /* and how many of them in a row led nowhere */
	gdouble          spoilt[2];   /* ground with no dry way down left: "spoilt ground" says for how long (0.120) */
	gboolean         far_to_go;   /* the guide leads somewhere far off: it does not stop for what is not near */
	gint             pit;         /* how high it has to come before the night's hole is behind it, G_MININT: it is (0.97) */
	guint            pit_tries;
	gint             hole;        /* how high it stood when it began to dig in, G_MININT: it has not */
	gint64           night_since; /* when it went into hiding, 0: it is not */
	guint            fetches;     /* legs walked towards what it lost, since it last died */
	gdouble          stood[3];    /* where it had ground under it last, alive */
	gdouble          died[2];     /* where it died last, when, and how often in a row about there */
	gint64           died_at;
	guint            deaths;
	gboolean         buried;      /* no way leads to what it lost: it is dug for */
	guint            fetch_kit;   /* goes at a pickaxe for that */
	guint            fetch_side;  /* it could not be dug for from here: from which side next, 0: from where it is (0.110) */
	gboolean         fetch_there; /* it has gone over to that side */
	gboolean         mends;       /* badly hurt and well fed: it walls itself in until that has healed (0.110) */
	gdouble          health_seen; /* as of the last frame (0.98) */
	const CraftItemDef *bites_of; /* (unowned) (nullable): what it ate or drank last, how many it had of it, */
	gint             bites_had;
	guint            bites;       /* and how often nothing came of it (0.122) */
	gdouble          site[2];     /* where its refinery stood when last heard of (0.122) */
	gboolean         has_site;
	gint             siding[2];   /* the line's middle at the old siding it fetches a car from (0.122) */
	gboolean         at_siding;
	gboolean         car_mended;  /* the car there is its own */
	gboolean         car_boxed;   /* it was at the toolbox since the car said what it lacks */
	gboolean         car_points;  /* the points lead to it */
	guint            car_goes;    /* goes at the act at hand that changed nothing */
	gdouble          fetching[2]; /* the body it is on its way to (0.122) */
	gint64           drain_until; /* it takes canisters out of a refinery that is full (0.122) */
	gint64           hurt_until;  /* something hurt it a moment ago (0.122) */
	guint            ran;         /* how often in a row it ran from a gun */
	gboolean         shot_at;     /* somebody with a gun sees it (0.122) */
	gboolean         warming;     /* it sits in its train until it is warm (0.122) */
	gdouble          warm_from;   /* and how cold it was when it came in */
	gint64           bitten;      /* until when what is about counts as having got at it */
	GArray          *grounds;     /* (owned) (element-type gdouble) pairs: where it saw animals */
	guint            hunts;       /* legs walked in a row for something to eat */
	gint             plots[PLOTS][3]; /* the farmland it tilled (0.123) */
	guint            plots_n;
	gint64           sows_until;  /* seeds are worth keeping until then */
};

/* a step, understood */
typedef struct
{
	CraftBrainStep  step;
	gchar          *target;
} Read;

static const struct { CraftBrainStep step; const gchar *label; const gchar *means; const gchar *words; } steps[] = {
	{ CRAFT_BRAIN_STEP_GATHER, "gather", "The player has to collect or find a material, an item or fuel and have it: mine it, chop it, fill it, pick it up.",
	  "gather mine find get collect smelt pack" },
	{ CRAFT_BRAIN_STEP_CRAFT, "craft", "The player has to make an item from others in a grid or a machine.", "make craft build better tools" },
	{ CRAFT_BRAIN_STEP_PLACE, "place", "The player has to set a block or a machine down in the world.", "place put barricade light run leave" },
	{ CRAFT_BRAIN_STEP_USE, "use", "The player has to press the use key on a block that stands in the world, to open or work it.", "use open research" },
	{ CRAFT_BRAIN_STEP_SEARCH, "search", "The player has to look through shelves, lockers, fridges or crates in buildings.", "search loot scavenge" },
	{ CRAFT_BRAIN_STEP_CONSUME, "consume", "The player has to eat or drink something.", "eat drink" },
	{ CRAFT_BRAIN_STEP_STOW, "keep_safe", "The player has to put something carried into the secure container.", "keep secure safe" },
	{ CRAFT_BRAIN_STEP_FIGHT, "fight", "The player has to kill a creature.", "kill fight down hunt" },
	{ CRAFT_BRAIN_STEP_DRIVE, "drive", "The player has to sit at the controls and drive, or pour the fuel they carry into the tank of a train or a vehicle.", "drive throttle cab tank" },
	{ CRAFT_BRAIN_STEP_GO, "go", "The player has to get to a place or to a person.", "reach meet go travel living village trader" },
	{ CRAFT_BRAIN_STEP_WAIT, "wait", "The player has to stay alive until a time of day comes.", "see live wait survive night morning" },
};

static const gchar *
step_label(
	CraftBrainStep step
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(steps); i++)
		if (steps[i].step == step)
			return steps[i].label;
	return "nothing";
}

/* what one looks through, as the guides have it */
static const gchar *const boxes[] = {
	"loot_chest", "fridge", "food_shelf", "snack_shelf", "kitchen_cabinet", "locker", "office_desk", "chest_freezer", "gun_rack", "dumpster",
	"car_trunk", "wreck_trunk", "supply_locker", "checkout_counter", "toolbox", NULL
};

/* what the guides call the places some of them stand in */
static const struct { const gchar *word; const gchar *box; } places[] = {
	{ "garage", "toolbox" }, { "hardware", "toolbox" }, { "wreck", "wreck_trunk" }, { "wreck", "car_trunk" }, { "police", "gun_rack" }, { "gun shop", "gun_rack" },
	{ "kitchen", "kitchen_cabinet" }, { "home", "kitchen_cabinet" },
};

/* what one hunts, and for a bed */
static const gchar *const game[] = { "cow", "pig", "sheep", "chicken", NULL };
static const gchar *const sheep[] = { "sheep", NULL };

const gchar *const craft_control_foes[] = {
	"zombie*", "spider", "ash_wraith", "magma_brute", "scrap_golem", "sentinel", "cinder_crawler", NULL
};

/* and the kinds of people who shoot at whoever they see (data/factions.yaml) */
static const gchar *const gunmen[] = { "scav", "pmc", "raider*", "bandit*", NULL };

/* the four sides of a machine */
static const gint beside[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };

static const gchar *const rules[] = {
	"respawn", "flee", "fight", "close", "heal", "drink", "eat", "night", "find-food", "fetch", "think", "step", "loot", "roam"
};

/* ── what can be told without a world ────────────────────────────────── */

/* whether that is one of the people who shoot on sight */
static gboolean
is_gunman(
	const CraftClientEntity *e
){
	const gchar *people = NULL;
	guint i;

	if (g_strcmp0(e->kind, "human") != 0 || e->extra == NULL || !g_variant_lookup(e->extra, "people", "&s", &people))
		return FALSE;
	for (i = 0; gunmen[i] != NULL; i++)
		if (g_pattern_match_simple(gunmen[i], people))
			return TRUE;
	return FALSE;
}

/**
 * craft_control_is_foe: (skip)
 * @e: a creature or a person
 *
 * Whether they attack: the monsters, and since 0.122 the people who shoot on
 * sight.  One was shot dead by strangers twelve times in an hour and a half
 * with a loaded pistol in its hand.
 *
 * Returns: whether they do
 */
gboolean
craft_control_is_foe(
	const CraftClientEntity *e
){
	guint i;

	for (i = 0; craft_control_foes[i] != NULL; i++)
		if (g_pattern_match_simple(craft_control_foes[i], e->kind))
			return TRUE;
	return is_gunman(e);
}

/**
 * craft_brain_flees_at:
 * @foes: how many enemies are close
 *
 * Together they bite twice as often as one alone, and faster than one gets
 * away: from two or more it goes sooner.
 *
 * Returns: the health at which it leaves a fight
 */
gdouble
craft_brain_flees_at(
	guint foes
){
	return FLEES_AT + 3.0 * (gdouble)MIN((foes > 0) ? foes - 1 : 0, 2);
}

/* the enemies within reach of it in a moment */
static guint
foes_close(
	CraftClient *c
){
	GHashTableIter iter;
	gpointer v;
	guint n = 0;

	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;

		if (hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), 2.0 * (e->pos[1] - c->pos[1])) <= 6.0 && craft_control_is_foe(e))
			n++;
	}
	return n;
}

/**
 * craft_brain_mends:
 * @already: whether it is at it
 * @health: how much is left of twenty
 * @food: the same of its food
 *
 * Whether it does nothing but heal (0.110): begun when next to dead, and gone
 * on with until it can take a fight again.  Under eighteen of food nothing
 * heals, so then it eats, or looks for something to.
 *
 * Returns: whether it walls itself in and waits
 */
gboolean
craft_brain_mends(
	gboolean already,
	gdouble  health,
	gdouble  food
){
	return food >= 18.0 && health > 0.0 && health <= (already ? MENDED : BLEEDING);
}

/**
 * craft_brain_second_fire:
 * @makes: pieces to be smelted
 * @burns: seconds what is carried burns
 * @piece: seconds one of them takes
 * @another: whether a second furnace can be had beside the first
 *
 * How many of them a second furnace is to do (0.112): half, sixteen in both at
 * the most, when that is worth it and there is enough to burn in each.
 *
 * Returns: its share, 0: the one furnace does it all
 */
guint
craft_brain_second_fire(
	guint    makes,
	gdouble  burns,
	gdouble  piece,
	gboolean another
){
	guint both = MIN(makes, 16u);

	return (another && makes >= 4 && burns >= 160.0 && burns >= both * piece) ? both / 2u : 0;
}

/**
 * craft_brain_decide:
 * @sense: how things stand
 *
 * The decision table: the first rule that holds.
 *
 * Returns: what to do next
 */
CraftBrainRule
craft_brain_decide(
	const CraftBrainSense *sense
){
	g_return_val_if_fail(sense != NULL, CRAFT_BRAIN_RULE_ROAM);

	if (sense->dead)
		return CRAFT_BRAIN_RULE_RESPAWN;
	if (sense->foe >= 0.0 && sense->foe < 9.0)
		return (sense->unarmed || sense->health <= craft_brain_flees_at(sense->foes)) ? CRAFT_BRAIN_RULE_FLEE : CRAFT_BRAIN_RULE_FIGHT;
	if (sense->window)
		return CRAFT_BRAIN_RULE_CLOSE;
	if (sense->health <= 12.0 && sense->medicine)
		return CRAFT_BRAIN_RULE_HEAL;
	if (sense->water <= 12.0 && sense->drink)
		return CRAFT_BRAIN_RULE_DRINK;
	/* (a full stomach heals: a hurt player eats sooner) */
	/* (at 14 it stayed there for half an hour: under 18 of food nothing heals, 0.98) */
	if (sense->meal && (sense->food <= 12.0 || (sense->health < 17.0 && sense->food < 18.0)))
		return CRAFT_BRAIN_RULE_EAT;
	/* (0.97) a whole night on foot was a death, and the pack with it */
	if (sense->night)
		return CRAFT_BRAIN_RULE_NIGHT;
	/* (at 6 it was too late: a mine is minutes deep, and a night nine minutes
	 * long.  And who passes an animal with nothing in the bag takes it along) */
	/* (nor does it go about its work with eight of health for thirteen minutes:
	 * with seventeen of food and none in the bag nothing healed, 0.102) */
	if (((!sense->meal && (sense->food <= HUNGRY || (sense->health <= HURT && sense->food < 18.0))) || sense->game) && !sense->food_rests)
		return CRAFT_BRAIN_RULE_FIND_FOOD;
	if (sense->lost)
		return CRAFT_BRAIN_RULE_FETCH;
	if (sense->step != CRAFT_BRAIN_STEP_NONE && !sense->understood)
		return CRAFT_BRAIN_RULE_THINK;
	if (sense->step != CRAFT_BRAIN_STEP_NONE && !sense->step_rests)
		return CRAFT_BRAIN_RULE_STEP;
	return sense->loot ? CRAFT_BRAIN_RULE_LOOT : CRAFT_BRAIN_RULE_ROAM;
}

/**
 * craft_brain_rule_to_string:
 * @rule: a rule
 *
 * Returns: (transfer none): its name in the journal
 */
const gchar *
craft_brain_rule_to_string(
	CraftBrainRule rule
){
	g_return_val_if_fail((guint)rule < G_N_ELEMENTS(rules), "?");
	return rules[rule];
}

/* lower case, everything else than letters and digits a single space, one before and one after */
static gchar *
plain_words(
	const gchar *text
){
	GString *s = g_string_new(" ");
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(s, g_ascii_tolower(*p));
		else if (s->str[s->len - 1] != ' ')
			g_string_append_c(s, ' ');
	}
	if (s->str[s->len - 1] != ' ')
		g_string_append_c(s, ' ');
	return g_string_free(s, FALSE);
}

/**
 * craft_brain_read_step:
 * @title: a guide step's title
 * @text: what it says
 *
 * What a step asks for by its words alone, for when there is no model to
 * ask: the title's verb first, then the text's.
 *
 * Returns: the kind of step
 */
CraftBrainStep
craft_brain_read_step(
	const gchar *title,
	const gchar *text
){
	g_autofree gchar *t = plain_words(title != NULL ? title : "");
	g_autofree gchar *x = plain_words(text != NULL ? text : "");
	guint pass;
	guint i;

	for (pass = 0; pass < 2; pass++)
	{
		const gchar *in = (pass == 0) ? t : x;
		const gchar *first = NULL;
		CraftBrainStep best = CRAFT_BRAIN_STEP_NONE;

		/* the word that comes first */
		for (i = 0; i < G_N_ELEMENTS(steps); i++)
		{
			g_auto(GStrv) words = g_strsplit(steps[i].words, " ", -1);
			guint k;

			for (k = 0; words[k] != NULL; k++)
			{
				g_autofree gchar *w = g_strdup_printf(" %s ", words[k]);
				const gchar *at = strstr(in, w);

				if (at != NULL && (first == NULL || at < first))
				{
					first = at;
					best = steps[i].step;
				}
			}
		}
		if (best != CRAFT_BRAIN_STEP_NONE)
			return best;
	}
	return CRAFT_BRAIN_STEP_WAIT;
}

/**
 * craft_brain_named_in:
 * @text: what is said
 * @names: (array zero-terminated=1): items and blocks ("stone_pickaxe"),
 *   tags with a # ("#planks")
 * @most: at most this many
 *
 * Which of @names the text speaks of, as people write them: a name counts
 * when its words stand there one after another, in one or in many, and not
 * where a longer name does ("stone pickaxe" is no "stone").
 *
 * Returns: (transfer full) (element-type utf8): the names, in the order the
 *   text has them
 */
GPtrArray *
craft_brain_named_in(
	const gchar         *text,
	const gchar * const *names,
	guint                most
){
	g_autofree gchar *in = plain_words(text);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	gsize len = strlen(in);
	g_autofree guint *taken = g_new0(guint, len + 1);   /* a letter → the length of the longest name over it */
	guint pass;
	guint i;

	/* first how long the longest name over each letter is, then who that is */
	for (pass = 0; pass < 2; pass++)
	{
		g_autoptr(GArray) at = g_array_new(FALSE, FALSE, 2 * sizeof(guint));

		for (i = 0; names[i] != NULL; i++)
		{
			g_autofree gchar *label = plain_words(names[i]);
			gsize n = strlen(label) - 1;     /* " stone pickaxe", without the last blank */
			const gchar *p;

			if (n < 4)
				continue;
			/* ("logs" and "log" are the same word: a tag's plural goes) */
			if (names[i][0] == '#' && label[n - 1] == 's')
				n--;
			{
				g_autofree gchar *stem = g_strndup(label, n);

				/* (everywhere it stands: "an incandescent lamp, not the lamp of
				 * crystal" speaks of both, 0.109) */
				for (p = strstr(in, stem); p != NULL; p = strstr(p + 1, stem))
				{
					gsize k;

					if (!(p[n] == ' ' || (p[n] == 's' && p[n + 1] == ' ') || (p[n] == 'e' && p[n + 1] == 's' && p[n + 2] == ' ')))
						continue;
					if (pass == 0)
					{
						for (k = 1; k < n; k++)
							taken[p - in + k] = MAX(taken[p - in + k], (guint)n);
					}
					else if (taken[p - in + 1] == n)
					{
						guint pair[2];

						pair[0] = (guint)(p - in);
						pair[1] = i;
						g_array_append_vals(at, pair, 1);
						break;
					}
				}
			}
		}
		if (pass == 1)
			while (at->len > 0 && out->len < most)
			{
				guint best = 0;
				guint k;

				for (k = 1; k < at->len; k++)
					if (((guint *)at->data)[2 * k] < ((guint *)at->data)[2 * best])
						best = k;
				g_ptr_array_add(out, g_strdup(names[((guint *)at->data)[2 * best + 1]]));
				g_array_remove_index(at, best);
			}
	}
	return out;
}

/**
 * craft_brain_titled:
 * @title: a step's title
 * @names: (array zero-terminated=1): what the step may be about
 *
 * The one thing a title names outright.  "Run a refinery" was taken for a step
 * about canisters, since its text ends with one, and four were made and set
 * down in a meadow, a mile from the oil (0.107).
 *
 * Returns: (transfer none) (nullable): that of @names, or %NULL when the title
 *   names none or several, or is about research
 */
const gchar *
craft_brain_titled(
	const gchar         *title,
	const gchar * const *names
){
	g_autoptr(GPtrArray) said = NULL;
	guint i;

	if (title == NULL || g_str_has_prefix(title, "Research "))
		return NULL;
	said = craft_brain_named_in(title, names, 2);
	for (i = 0; said->len == 1 && names[i] != NULL; i++)
		if (strcmp(names[i], g_ptr_array_index(said, 0)) == 0)
			return names[i];
	return NULL;
}

/**
 * craft_brain_meant:
 * @title: a step's title
 * @text: (nullable): what the step says
 * @names: (array zero-terminated=1): what the step may be about
 *
 * What a title names, by what its text calls it.  "Light a lamp" names the
 * lamp of glow crystal, but its text speaks of incandescent ones: a player
 * dug for crystal at the bottom of the world for ten minutes, set the wrong
 * lamp down and was no further (0.108).
 *
 * Returns: (transfer none) (nullable): that of @names, or %NULL when the title
 *   names none or several, or the text speaks of more than one kind of it
 */
const gchar *
craft_brain_meant(
	const gchar         *title,
	const gchar         *text,
	const gchar * const *names
){
	const gchar *plain = craft_brain_titled(title, names);
	const gchar *kind = NULL;
	g_autoptr(GPtrArray) said = NULL;
	g_autofree gchar *end = NULL;
	guint i;

	if (plain == NULL || text == NULL)
		return plain;
	/* (the longest name over a word is the one that counts: "incandescent
	 * lamps" alone does not say "lamp") */
	said = craft_brain_named_in(text, names, G_MAXUINT);
	end = g_strdup_printf("_%s", plain);
	for (i = 0; i < said->len; i++)
	{
		const gchar *name = g_ptr_array_index(said, i);

		if (!g_str_has_suffix(name, end))
			continue;
		if (kind != NULL)
			return NULL;
		kind = name;
	}
	if (kind == NULL)
		return plain;
	/* (both are spoken of: not for the words to say) */
	if (g_ptr_array_find_with_equal_func(said, plain, g_str_equal, NULL))
		return NULL;
	for (i = 0; names[i] != NULL; i++)
		if (strcmp(names[i], kind) == 0)
			return names[i];
	return plain;
}

/**
 * craft_brain_way_on:
 * @way: the way so far; all zero to begin with
 * @from: (array fixed-size=2): where it stands
 * @to: (array fixed-size=2): where it goes
 * @next: (out caller-allocates) (array fixed-size=2): where to walk now
 *
 * The next leg of a long way (0.131).  Straight on while that brings it nearer.
 * Where it does not, round what is there: one leg to one side and on, then two
 * to the other, then four, then eight.  One looks only as far as the land is loaded, and a
 * player stood on the same mountain for a quarter of an hour, with the village
 * behind it.
 *
 * Returns: whether this leg goes round something
 */
gboolean
craft_brain_way_on(
	CraftBrainWay *way,
	const gdouble  from[2],
	const gdouble  to[2],
	gdouble        next[2]
){
	gdouble d = hypot(to[0] - from[0], to[1] - from[1]);
	gdouble a;

	if (way->best <= 0.0 || hypot(way->to[0] - to[0], way->to[1] - to[1]) > 30.0)
	{
		memset(way, 0, sizeof(*way));
		way->to[0] = to[0];
		way->to[1] = to[1];
		way->best = d + 2.0 * WAY_NEARER;
	}
	next[0] = to[0];
	next[1] = to[1];
	if (d < way->best - WAY_NEARER)
	{
		way->best = d;
		way->round = 0;
		way->legs = 0;
		return FALSE;
	}
	if (way->legs == 0)
	{
		way->round = way->round % WAY_ROUNDS + 1;
		way->legs = (1u << (way->round - 1)) + 1;
	}
	/* (the last leg of each round is straight on again) */
	if (--way->legs == 0)
		return FALSE;
	a = atan2(to[1] - from[1], to[0] - from[0]) + ((way->round % 2 == 1) ? 1.0 : -1.0) * G_PI * 0.45;
	next[0] = floor(from[0] + cos(a) * WAY_LEG);
	next[1] = floor(from[1] + sin(a) * WAY_LEG);
	return TRUE;
}

/**
 * craft_brain_easiest:
 * @index: the recipes
 * @names: (element-type utf8): things any one of which will do
 * @have: (element-type utf8 guint): what is carried, by name
 *
 * Which of @names takes the least that is not there yet (0.130).  "Build a
 * station" speaks of three, none of them was it, and a player with paper for
 * thirty intel desks looked into cupboards for half an hour.
 *
 * Returns: (transfer none) (nullable): that of @names, the first of several as
 *   good; %NULL when none of them can be made at all
 */
const gchar *
craft_brain_easiest(
	CraftRecipeIndex *index,
	GPtrArray        *names,
	GHashTable       *have
){
	const gchar *best = NULL;
	guint least = G_MAXUINT;
	guint i;

	for (i = 0; i < names->len; i++)
	{
		const gchar *name = g_ptr_array_index(names, i);
		g_autoptr(CraftRecipePlan) plan = craft_recipe_index_plan(index, name, 1, have, NULL, NULL);
		guint lacks = 0;
		guint k;

		if (plan == NULL || plan->steps->len == 0)
			continue;
		for (k = 0; k < plan->raw->len; k++)
		{
			const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, k);

			lacks += (r->need > r->have) ? r->need - r->have : 0;
		}
		if (lacks < least)
		{
			least = lacks;
			best = name;
		}
	}
	return best;
}

/* ── the journal ─────────────────────────────────────────────────────── */

/* (further down) */
static gboolean under_ground (CraftClient *c);
static GStrv all_names (CraftClient *c);
static void spoils_ground (CraftBrain *b);

G_GNUC_PRINTF(2, 3)
static void
note(
	CraftBrain  *b,
	const gchar *format,
	...
){
	CraftClient *c = b->control->client;
	g_autofree gchar *what = NULL;
	guint t = (guint)(c->world_time % 24000);
	guint of_day = ((t / 1000u + 6u) % 24u) * 60u + t % 1000u * 60u / 1000u;
	va_list args;

	va_start(args, format);
	what = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(b->journal, g_strdup_printf("%02u:%02u %s", of_day / 60u, of_day % 60u, what));
	if (b->journal->len > KEPT_LINES)
		g_ptr_array_remove_index(b->journal, 0);
	g_message("brain: %s", what);
}

static gboolean
resting(
	CraftBrain  *b,
	const gchar *key
){
	const gint64 *until = g_hash_table_lookup(b->rests, key);

	return until != NULL && *until > g_get_monotonic_time();
}

static void
rest(
	CraftBrain  *b,
	const gchar *key,
	gint64       for_
){
	gint64 *until = g_new(gint64, 1);

	*until = g_get_monotonic_time() + for_;
	g_hash_table_replace(b->rests, g_strdup(key), until);
}

/* ── acting ──────────────────────────────────────────────────────────── */

/* the furnace it looked after is empty, or gone: the one beside it, if that was
 * lit too */
static void
next_fire(
	CraftBrain *b
){
	b->kiln_on = b->fire_on;
	b->fire_on = FALSE;
	b->fire_wants = 0;
	if (!b->kiln_on)
		return;
	memcpy(b->kiln, b->fire, sizeof(b->kiln));
	b->kiln_done = b->fire_done;
	b->kiln_tries = 0;
	g_free(b->kiln_item);
	b->kiln_item = g_steal_pointer(&b->fire_item);
}

/* whether a furnace touches the bench it cannot get at: in a niche or a tunnel
 * of its own there is only one side to either (0.116) */
static gboolean
furnace_before_bench(
	CraftBrain *b
){
	gint bench[3];
	gint fire[3];

	return craft_control_nearest(b->control, "crafting_table", 6, TRUE, bench) && craft_control_nearest(b->control, "furnace", 6, TRUE, fire) &&
	       ABS(bench[0] - fire[0]) <= 1 && ABS(bench[1] - fire[1]) <= 1 && ABS(bench[2] - fire[2]) <= 1;
}

static void
on_completed(
	LrgCommandCall *call,
	gpointer        data
){
	CraftBrain *b = data;
	JsonNode *result = lrg_command_call_get_result(call);
	const GError *error = lrg_command_call_get_error(call);
	JsonObject *o = (result != NULL && JSON_NODE_HOLDS_OBJECT(result)) ? json_node_get_object(result) : NULL;
	gboolean ok = error == NULL && (o == NULL || !json_object_has_member(o, "ok") || json_object_get_boolean_member(o, "ok"));
	const gchar *why = (error != NULL) ? error->message : (o != NULL && json_object_has_member(o, "why")) ? json_object_get_string_member(o, "why") : "";
	g_autofree gchar *got = NULL;

	if (b->call != call)
		return;
	if (o != NULL && json_object_has_member(o, "gained"))
	{
		g_autoptr(JsonNode) n = json_node_new(JSON_NODE_OBJECT);

		json_node_set_object(n, json_object_get_object_member(o, "gained"));
		got = json_to_string(n, FALSE);
	}
	/* (and how hurt it is: a journal of deaths did not say what led up to them) */
	{
		g_autofree gchar *hurt = (b->control->client->health < 15.0) ? g_strdup_printf(" [health %.0f]", b->control->client->health) : NULL;

		note(b, "%s: %s%s%s%s%s", b->doing, ok ? "done" : "FAILED", *why != '\0' ? ", " : "", why, got != NULL ? got : "", hurt != NULL ? hurt : "");
	}
	if (b->key != NULL && g_strcmp0(b->key, "roam") == 0)
		b->lost = ok ? 0 : b->lost + 1;
	b->hemmed = !ok && why != NULL && g_str_has_prefix(why, "what is set up here is in the way");
	if (ok && b->key != NULL && strcmp(b->key, "mine") == 0)
		b->mine_failed = 0;
	/* (it slept, and the morning is there: the first grey hour is no night to it
	 * any more, or it walks off and leaves the bed standing) */
	if (ok && b->key != NULL && strcmp(b->key, "bed") == 0 && b->control->client->world_time % 24000u < 1000u)
		rest(b, "night", 60 * G_USEC_PER_SEC);
	/* (its own only: not that of a house it slept in) */
	if (ok && b->key != NULL && strcmp(b->key, "place crafting_table") == 0)
		g_hash_table_remove(b->rests, "shut table");
	if (ok && b->key != NULL && strcmp(b->key, "place bed") == 0)
	{
		static const gchar *const halves[] = { "bed_foot", "bed_head", "bed" };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(halves); i++)
			if (craft_control_nearest(b->control, halves[i], 8, FALSE, b->cot))
			{
				b->has_cot = TRUE;
				b->cot_tries = 0;
				break;
			}
	}
	/* the generator is open: coal goes in next, and what is in the desk is
	 * studied then (no second set of samples) */
	if (ok && b->key != NULL && strcmp(b->key, "stoke") == 0)
	{
		const gboolean desks = b->dark;

		b->stoking = TRUE;
		b->dark = FALSE;
		rest(b, "stoke", 5 * 60 * G_USEC_PER_SEC);
		/* (a bench is no desk; and it was the desk's, not the refinery's: it waited
		 * four minutes for a desk that had nothing to do, 0.113) */
		if (b->work_phase == 0 && desks)
			rest(b, "studying", 4 * 60 * G_USEC_PER_SEC);
	}
	if (ok && b->key != NULL && g_str_has_prefix(b->key, "dig "))
		b->slow = 0;
	/* (set down again a moment later it stayed behind, at the bottom of a mine,
	 * and the pickaxe wore out halfway up, 0.114) */
	/* (but not when nothing was made at it: two rules set it down and packed it
	 * up in turns, for two minutes, 0.115) */
	if (ok && b->key != NULL && ((strcmp(b->key, "no taking crafting_table") == 0 && b->bench_used) || strcmp(b->key, "no taking furnace") == 0 || strcmp(b->key, "no taking research_desk") == 0))
	{
		g_autofree gchar *k = g_strdup_printf("take %s", b->key + strlen("no taking "));

		g_hash_table_remove(b->rests, k);
	}
	/* (its furnace stood before its bench: that one is out of the way now, and
	 * the bench comes along after all.  It went off without it, 0.116) */
	if (ok && g_strcmp0(b->key, "no taking furnace") == 0 && b->bench_shut)
		g_hash_table_remove(b->rests, "take crafting_table");
	if (g_strcmp0(b->key, "no taking crafting_table") == 0 || (ok && g_strcmp0(b->key, "no taking furnace") == 0))
		b->bench_shut = !ok && strstr(why, "in the way is furnace") != NULL;
	if (ok && g_strcmp0(b->key, "no taking crafting_table") == 0)
		b->bench_used = FALSE;
	else if (ok && b->doing != NULL && strstr(b->doing, ": craft ") != NULL && strstr(b->doing, "_table\"") == NULL && strstr(b->doing, "_planks\"") == NULL && strstr(b->doing, "\"stick\"") == NULL)
		b->bench_used = TRUE;
	if (ok && b->doing != NULL && strstr(b->doing, ": use ") != NULL && strstr(b->doing, "\"research_desk\"") != NULL)
		b->shut_tries = 0;
	if (b->key != NULL && strcmp(b->key, "empty the furnace") == 0)
	{
		b->kiln_shut = !ok && why != NULL && strstr(why, "no way there") != NULL;
		if (b->kiln_shut)
			g_hash_table_remove(b->rests, b->key);
	}
	if (b->key != NULL && strcmp(b->key, "fill the furnace") == 0)
		b->kiln_on = ok;
	else if (b->key != NULL && strcmp(b->key, "empty the furnace") == 0 && (ok || ++b->kiln_tries > 2))
		next_fire(b);
	else if (ok && b->key != NULL && strcmp(b->key, "second fire") == 0 && strstr(b->doing, ": smelt ") != NULL)
	{
		b->fire_on = TRUE;
		b->fire_wants = 0;
	}
	/* (where its generator stands: with the lamp made eighty blocks from it a
	 * second one was built, a quarter of an hour's work, 0.102) */
	if (ok && b->doing != NULL && strstr(b->doing, ": place ") != NULL && strstr(b->doing, "\"combustion_generator\"") != NULL &&
	    craft_control_nearest(b->control, "combustion_generator", 12, TRUE, b->engine))
	{
		b->has_engine = TRUE;
		b->engine_goes = 0;
	}
	/* (each pickaxe has its own goes: they were counted over a whole life, and
	 * from the third on it scratched its way up by hand with the makings of one
	 * in the bag, two minutes each time, 0.98) */
	if (ok && b->key != NULL && g_str_has_prefix(b->key, "make ") && g_str_has_suffix(b->key, "_pickaxe"))
		b->climb_kit = 0;
	if (ok)
		b->broken_off = 0;
	if (ok && b->key != NULL && g_str_has_prefix(b->key, "make "))
		b->crammed = 0;
	if (ok && g_strcmp0(b->key, "to the well") == 0)
		b->lowered = 0;
	if (ok)
		b->done++;
	else
	{
		b->failed++;
		/* (no room for the bench where it stands, in a pit of one block by the
		 * water: it was tried for four minutes, 0.105.  Each such failure counts
		 * for three goes; the first is the free ground, and a niche comes next) */
		if (b->climb_kit > 0 && b->doing != NULL && strstr(b->doing, ": place ") != NULL && strstr(b->doing, "\"crafting_table\"") != NULL)
			b->climb_kit += 2;
		/* (what was not set down does not count as having been, and a leg that
		 * something broke off is no way that is shut) */
		if (b->counted && b->uses > 0)
			b->uses--;
		if (g_str_has_prefix(why, "an enemy") || g_str_has_prefix(why, "something else"))
			memset(b->trail_goal, 0, sizeof b->trail_goal);
		if (b->doing != NULL && strstr(b->doing, ": fight ") != NULL &&
		    (strstr(why, "no way there") != NULL || strstr(why, "stuck at") != NULL || strstr(why, "not done after") != NULL))
		{
			g_autofree gchar *foe = g_strdup_printf("foe %u", b->foe);

			/* (an animal behind a wall is still there in five minutes, and there
			 * are others: it went for the same cow all day, 0.98) */
			/* (and one it could not get at twice is let be for longer: two of them
			 * behind a wall called it away from the furnace in turns, eight times,
			 * 0.103.  What bites is another matter, see nearest_foe()) */
			{
				g_autofree gchar *again = g_strdup_printf("foe %u again", b->foe);
				gboolean twice = resting(b, again);

				rest(b, foe, (g_str_has_prefix(b->doing, "find-food") ? 10 : twice ? 5 : 1) * 60 * (gint64)G_USEC_PER_SEC);
				rest(b, again, 8 * 60 * (gint64)G_USEC_PER_SEC);
			}
		}
		/* (a body it cannot get to, with others about: those first) */
		if (b->control->client->grid_on && b->doing != NULL && g_str_has_prefix(b->doing, "fetch: walk") && (strstr(why, "stuck at") != NULL || strstr(why, "no way there") != NULL))
		{
			g_autofree gchar *mark = g_strdup_printf("mark %.0f %.0f", floor(b->fetching[0]), floor(b->fetching[1]));

			rest(b, mark, 10 * 60 * (gint64)G_USEC_PER_SEC);
		}
		/* (it dropped what it had deep in a mine: next time with a pickaxe) */
		if (g_strcmp0(b->key, "fetch") == 0 && strstr(why, "no way there") != NULL)
			b->buried = TRUE;
		if (strstr(why, "no room") != NULL)
		{
			b->no_room = 4;
			b->crammed++;
			rest(b, "make room", RESTS / 6);
		}
		/* its desk or the furnace it filled is under it, or behind rock: a way is
		 * dug to where that stands.  It stood on the hill over its cave with all
		 * the samples in the bag, and roamed for half an hour, 0.105 */
		if (b->doing != NULL && strstr(why, "no way there") != NULL && !resting(b, "dug there") &&
		    ((strstr(b->doing, ": use ") != NULL && strstr(b->doing, "\"research_desk\"") != NULL) ||
		     (b->kiln_on && g_strcmp0(b->key, "empty the furnace") == 0)))
		{
			memcpy(b->shut, (strstr(b->doing, ": use ") != NULL) ? b->desk : b->kiln, sizeof(b->shut));
			b->shut_on = TRUE;
		}
		/* (its own furnace stands before it, in a niche: that is taken up, and
		 * then it is tried again, 0.116) */
		else if (b->doing != NULL && strstr(b->doing, ": craft ") != NULL && strstr(why, "no way there") != NULL && !b->kiln_on && !resting(b, "unblock") &&
		         furnace_before_bench(b))
		{
			rest(b, "unblock", RESTS);
			b->unblocks = TRUE;
		}
		/* a table one cannot get at any more: another is quicker than a way to it */
		else if (b->doing != NULL && strstr(b->doing, ": craft ") != NULL && (strstr(why, "no way there") != NULL || strstr(why, "stuck at") != NULL || strstr(why, "does not open") != NULL) &&
		    !resting(b, "shut table"))
		{
			/* (the next one may stand as near, behind the same wall: then none of
			 * those about, but one of its own.  It walked off, a cracker's steel in
			 * its bag, and into a fight, 0.117) */
			if (resting(b, "old table"))
				rest(b, "shut table", 3 * RESTS);
			rest(b, "old table", 3 * RESTS);
		}
		/* and a furnace */
		else if (b->doing != NULL && strstr(b->doing, ": smelt ") != NULL && (strstr(why, "no way there") != NULL || strstr(why, "stuck at") != NULL) &&
		         !resting(b, "old furnace"))
			rest(b, "old furnace", 3 * RESTS);
		/* (deep under other rock, and something came of it: on with it once more
		 * before it is given up.  It had half its first stone, and walked 600
		 * blocks for the rest, 0.97) */
		else if (b->key != NULL && g_str_has_prefix(b->key, "dig ") && strstr(why, "not done after") != NULL && got != NULL && strcmp(got, "{}") != 0 && b->slow++ < 2)
			;
		else if (b->key != NULL)
		{
			b->slow = 0;
			/* (a cave, water or a drop in the way: another way at once) */
			if (strcmp(b->key, "mine") == 0 && b->mine_failed++ < 4)
				b->mined += 6u - b->mined % 6u;
			else if (strcmp(b->key, "mine") == 0 && !craft_brain_deep_down(b->control->client) && !under_ground(b->control->client))
				spoils_ground(b);
			else if (strcmp(b->key, "wire up") == 0)
				/* (another side of it, at once) */
				b->bad_sides |= 1u << b->wire_side;
			/* (a pond over it: from the other sides, and then it may lie there.  It
			 * began at the same shore every time, and walked 250 blocks to the
			 * guide's marker and back in between, five times, 0.109) */
			else if (strcmp(b->key, "fetch") == 0 && b->buried && (strstr(why, "is in the way") != NULL || strstr(why, "cannot be dug") != NULL))
			{
				b->fetch_there = FALSE;
				if (++b->fetch_side > 4)
					b->fetches = FETCH_LEGS;
			}
			else
			{
				b->mine_failed = 0;
				/* (a few steps on there is room) */
				/* (one that cannot be got at is left alone by itself: with every
				 * fight put off for as long it stood there and was bitten to death,
				 * 0.98; nor is one cow behind a fence all there is to eat) */
				rest(b, b->key, (g_str_has_prefix(b->key, "place") || strcmp(b->key, "night") == 0) ? RESTS / 6 :
				                (strcmp(b->key, "fight") == 0 || strcmp(b->key, "food") == 0) ? RESTS / 30 :
				                (strcmp(b->key, "fetch") == 0 && b->buried) ? RESTS / 6 :
				                /* (nothing is wrong with the way: on with it after the fight.  It
				                 * stood four blocks from the seep and went somewhere else, 0.99) */
				                (g_str_has_prefix(why, "an enemy") && b->broken_off++ < 5) ? RESTS / 30 :
				                /* (a dug way goes down sixteen blocks before a drop and says so:
				                 * the next one goes down as many more; and a thousand
				                 * blocks are more than one walk) */
				                (strcmp(b->key, "to the well") == 0 && (strstr(why, "there is a drop") != NULL || strstr(why, "not done after") != NULL) && b->lowered++ < 8) ? RESTS / 30 :
				                
				                /* (it lies at the feet, and room is made for it: on with it.  It walked
				                 * off for a minute and a half, 0.117) */
				                (g_str_has_prefix(b->key, "make ") && strstr(why, "did not arrive") != NULL) ? RESTS / 18 :
				                (strcmp(b->key, "to the engine") == 0 || strcmp(b->key, "empty the furnace") == 0) ? RESTS / 18 : RESTS);
			}
		}
		/* a box one cannot get to: the others about it are behind the same wall */
		if (b->box_tried)
		{
			guint i;

			for (i = 0; boxes[i] != NULL; i++)
			{
				JsonArray *a = craft_control_find(b->control, boxes[i], 40, 40);
				guint k;

				for (k = 0; k < json_array_get_length(a); k++)
				{
					JsonObject *found = json_array_get_object_element(a, k);
					JsonArray *at = json_object_has_member(found, "cell") ? json_object_get_array_member(found, "cell") : NULL;
					gint p[3] = { 0, 0, 0 };
					guint q;

					for (q = 0; at != NULL && q < 3; q++)
						p[q] = (gint)json_array_get_double_element(at, q);

					if (at != NULL && ABS(p[0] - b->box[0]) <= 12 && ABS(p[2] - b->box[2]) <= 12 && ABS(p[1] - b->box[1]) <= 2)
						g_hash_table_add(b->searched, g_strdup_printf("%d %d %d", p[0], p[1], p[2]));
				}
				json_array_unref(a);
			}
		}
	}
	b->box_tried = FALSE;
	b->counted = FALSE;
	g_clear_pointer(&b->doing, g_free);
	g_clear_pointer(&b->key, g_free);
	g_clear_object(&b->call);
	b->next = g_get_monotonic_time() + (ok ? 150000 : 600000);
}

/* does one thing with a tool of the control surface; @params is taken */
static void
act(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *key,
	const gchar    *tool,
	JsonObject     *params
){
	g_autoptr(JsonNode) n = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *args = NULL;
	LrgCommandCall *call;

	json_node_take_object(n, (params != NULL) ? params : json_object_new());
	args = json_to_string(n, FALSE);
	g_free(b->doing);
	g_free(b->key);
	b->doing = g_strdup_printf("%s: %s %s", craft_brain_rule_to_string(rule), tool, args);
	b->key = g_strdup(key);
	b->began = g_get_monotonic_time();
	call = lrg_command_registry_invoke(b->control->registry, tool, json_node_get_object(n), "brain");
	b->call = call;
	/* (a tool that answers at once has done so already) */
	if (lrg_command_call_is_done(call))
		on_completed(call, b);
	else
		g_signal_connect(call, "completed", G_CALLBACK(on_completed), b);
}

static JsonObject *
with_string(
	const gchar *name,
	const gchar *value
){
	JsonObject *o = json_object_new();

	json_object_set_string_member(o, name, value);
	return o;
}

/* eats, drinks or takes something carried */
static void
take_in(
	CraftBrain         *b,
	CraftBrainRule      rule,
	const gchar        *key,
	const CraftItemDef *def
){
	JsonObject *o = with_string("with", def->name);

	json_object_set_boolean_member(o, "up", TRUE);
	/* (nothing came of it three times: not now.  It bit into the same apple for
	 * six minutes in the cab, until it was dead, 0.122) */
	if (def == b->bites_of && craft_control_count(b->control, def->name) >= b->bites_had)
		b->bites++;
	else
		b->bites = 0;
	b->bites_of = def;
	b->bites_had = craft_control_count(b->control, def->name);
	if (b->bites >= 3)
	{
		b->bites = 0;
		rest(b, key, RESTS / 3);
	}
	act(b, rule, key, "use", o);
}

/* ── what is carried ─────────────────────────────────────────────────── */

typedef gboolean (*Wanted)(const CraftItemDef *def);

static gboolean
is_meal(
	const CraftItemDef *def
){
	return def->food > 0 && strstr(def->name, "rotten") == NULL && g_strcmp0(def->name, "soda") != 0;
}

static gboolean
is_drink(
	const CraftItemDef *def
){
	return g_strcmp0(def->name, "water_bottle") == 0 || g_strcmp0(def->name, "soda") == 0;
}

static gboolean
is_medicine(
	const CraftItemDef *def
){
	return def->heal > 0.0;
}

static const CraftItemDef *
carried_one(
	CraftClient *c,
	Wanted       wanted
){
	const CraftItemDef *best = NULL;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && wanted(def) && (best == NULL || def->food > best->food))
			best = def;
	}
	return best;
}

/* rubble there is more than one stack of, and that is not @wanted; NULL: none */
static const CraftItemDef *
rubble(
	CraftClient *c,
	const gchar *wanted
){
	static const gchar *const kinds[] = { "cobblestone", "dirt", "marble", "granite", "limestone", "sandstone", "sand", "deepslate", "basalt", "gravel", NULL };
	guint i;
	guint k;

	for (k = 0; kinds[k] != NULL; k++)
	{
		const CraftItemDef *def = craft_item_registry_get(c->items, craft_item_registry_lookup(c->items, kinds[k]));
		guint stacks = 0;

		for (i = 0; def != NULL && i < CRAFT_CLIENT_INV_SLOTS; i++)
			stacks += (!craft_item_stack_is_empty(&c->inv[i]) && craft_item_registry_get(c->items, c->inv[i].item) == def) ? 1 : 0;
		if (stacks > 1 && g_strcmp0(kinds[k], wanted) != 0)
			return def;
	}
	return NULL;
}

/* stone for tools, of the kind there is most of: a pickaxe takes three of one */
static gint
stone_carried(
	CraftBrain *b
){
	const GPtrArray *m = craft_recipe_index_tag_members(b->control->client->recipe_index, "stone_like");
	gint most = 0;
	guint i;

	for (i = 0; m != NULL && i < m->len; i++)
		most = MAX(most, craft_control_count(b->control, g_ptr_array_index((GPtrArray *)m, i)));
	return most;
}

/* how many pockets are empty (the slots after them are a grid player's, and
 * never filled here) */
static guint
pockets_free(
	CraftClient *c
){
	guint n = 0;
	guint i;

	for (i = 0; i < CRAFT_INVENTORY_PLAYER_SIZE; i++)
		n += craft_item_stack_is_empty(&c->inv[i]) ? 1 : 0;
	return n;
}

/* what is carried for nothing when the pockets are full; NULL: nothing is */
static const CraftItemDef *
surplus(
	CraftClient *c,
	const gchar *wanted,
	const gchar *read
){
	static const gchar *const junk[] = { "paper", "empty_bottle", "spark_plug", "wetsuit", "scuba_tank", "swim_fins", "bone", "rotten_flesh", "gravel", "granite", NULL };
	const CraftItemDef *drink = NULL;
	const CraftItemDef *meal = NULL;
	guint drinks = 0;
	guint meals = 0;
	guint sheets = 0;
	guint i;
	guint k;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->inv[i]) && c->inv[i].item == craft_item_registry_lookup(c->items, "paper"))
			sheets += c->inv[i].count;
	/* (rubble by the stack, before a gun or a coat goes, 0.97) */
	{
		const CraftItemDef *def = rubble(c, wanted);

		if (def != NULL)
			return def;
	}

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def == NULL || g_strcmp0(def->name, wanted) == 0)
			continue;
		/* (the paper for its desk went out by the handful, 0.130) */
		if (strcmp(def->name, "paper") == 0 && read != NULL && strstr(read, "paper") != NULL && sheets <= 16)
			continue;
		/* (a second bag like the one on its back, folded: nine squares of its
		 * sixteen, and the battery found no room, 0.128) */
		for (k = 0; c->grid_on && k < 2; k++)
			if (!craft_item_stack_is_empty(&c->grid_gear[k]) && c->grid_gear[k].item == c->inv[i].item)
				return def;
		/* (paper is what books and boards are made of, where one builds) */
		if (g_strv_contains(junk, def->name) && (c->grid_on || strcmp(def->name, "paper") != 0))
			return def;
		/* the second pistol (of what wears out: a second ember heart was thrown
		 * away as one, and every rocket takes one) */
		/* (nor a pickaxe: two are what a deep mine takes, 0.114) */
		for (k = 0; def->max_stack == 1 && def->durability > 0 && (c->grid_on || def->tool != CRAFT_TOOL_PICKAXE) && k < i; k++)
			if (c->inv[k].item == c->inv[i].item)
				return def;
		/* (fuel out of the refinery that was in the way of the one it wanted, and
		 * heavy to nobody: four stacks of it were carried down a mine, 0.114) */
		if (!c->grid_on && (strcmp(def->name, "heavy_oil_canister") == 0 || strcmp(def->name, "lubricant_canister") == 0 || strcmp(def->name, "kerosene_canister") == 0))
			return def;
		/* (what there is most of) */
		if (is_drink(def))
		{
			drinks += c->inv[i].count;
			if (drink == NULL || craft_item_registry_lookup(c->items, drink->name) != c->inv[i].item)
				drink = def;
		}
		else if (is_meal(def))
		{
			meals += c->inv[i].count;
			meal = def;
		}
	}
	return (drinks > 12) ? drink : (meals > 16) ? meal : NULL;
}

/* earth and stone nothing it does takes, not one stack of it: with moss, clay
 * and four colours of earth in the bag the ore lay at its feet (0.104) */
static const CraftItemDef *
ballast(
	CraftClient *c,
	const gchar *wanted
){
	static const gchar *const kinds[] = { "deepslate", "basalt", "marble", "granite", "gravel", "moss_block", "mud", "magma", "brown_terracotta",
	                                      "orange_terracotta", "red_terracotta", "white_terracotta", "yellow_terracotta", "raw_bauxite", NULL };
	const GPtrArray *stone = craft_recipe_index_tag_members(c->recipe_index, "stone_like");
	guint16 cobble = craft_item_registry_lookup(c->items, "cobblestone");
	const CraftItemDef *spare = NULL;
	guint cobbles = 0;
	guint most = 0;
	guint i;
	guint k;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		cobbles += (!craft_item_stack_is_empty(&c->inv[i]) && c->inv[i].item == cobble) ? c->inv[i].count : 0;
	/* (not the stone for the next pickaxes, where there is little other, 0.114:
	 * the biggest stack of one kind.  With three of cobblestone all the rest
	 * went, and those three went into the stair up, 0.118) */
	for (i = 0; cobbles < 16 && stone != NULL && i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		for (k = 0; def != NULL && c->inv[i].item != cobble && c->inv[i].count > most && k < stone->len; k++)
			if (g_strcmp0(def->name, g_ptr_array_index((GPtrArray *)stone, k)) == 0)
			{
				spare = def;
				most = c->inv[i].count;
			}
	}
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def != spare && g_strv_contains(kinds, def->name) && g_strcmp0(def->name, wanted) != 0)
			return def;
	}
	return NULL;
}

/* how @out is thrown away: rubble all but a stack, what is good for nothing to
 * the last piece (0.112: one stack at a time that was seven minutes of ninety) */
static JsonObject *
out_with(
	CraftClient        *c,
	const CraftItemDef *out,
	const gchar        *wanted
){
	JsonObject *o = with_string("with", out->name);

	if (c->grid_on)
		return o;
	if (rubble(c, wanted) == out)
		json_object_set_int_member(o, "keep", 64);
	else if (ballast(c, wanted) == out)
		json_object_set_int_member(o, "keep", 0);
	return o;
}

/*
 * oddment:
 *
 * With hardly a pocket free: what it picked up in passing, and tools it has a
 * better one of (0.108).  Thirty-six stacks, of seeds and flowers and a wooden
 * pickaxe, and the sticks it made found no room.
 * @read is the guide's step: what that speaks of stays.
 *
 * Returns: (nullable): what goes next
 */
static const CraftItemDef *
oddment(
	CraftClient *c,
	const gchar *wanted,
	const gchar *read
){
	static const gchar *const kinds[] = { "bluebell", "poppy", "dandelion", "fern", "dead_bush", "sapling", "flint", "sandstone", "limestone",
	                                      "red_mushroom", "brown_mushroom", "feather", "dirt", NULL };
	guint pickaxes = 0;
	guint pass;
	guint i;
	guint k;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		pickaxes += (def != NULL && def->tool == CRAFT_TOOL_PICKAXE) ? 1 : 0;
	}
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		{
			const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);
			g_autofree gchar *label = NULL;
			g_autofree gchar *low = NULL;
			gboolean goes = FALSE;

			if (def == NULL || g_strcmp0(def->name, wanted) == 0)
				continue;
			/* the wooden pickaxe beside one of iron, the stone sword beside that */
			/* (but not the spare one goes down a mine with: it made one of wood and
			 * threw it away as the lesser, nine times, 0.120) */
			if (pass == 0 && (def->tool != CRAFT_TOOL_PICKAXE || pickaxes > 2))
				for (k = 0; k < CRAFT_CLIENT_INV_SLOTS && !goes; k++)
				{
					const CraftItemDef *other = craft_item_stack_is_empty(&c->inv[k]) ? NULL : craft_item_registry_get(c->items, c->inv[k].item);

					if (other == NULL || other == def)
						continue;
					goes = (def->tool != CRAFT_TOOL_NONE && other->tool == def->tool && other->tier > def->tier && g_str_has_prefix(def->name, "wooden_")) ||
					       (g_strcmp0(def->name, "stone_sword") == 0 && g_strcmp0(other->name, "iron_sword") == 0);
				}
			else
				goes = g_strv_contains(kinds, def->name) || g_str_has_suffix(def->name, "_seeds");
			if (!goes)
				continue;
			label = craft_recipe_humanize(def->name);
			low = g_ascii_strdown(label, -1);
			if (read == NULL || strstr(read, low) == NULL)
				return def;
		}
	return NULL;
}

/**
 * craft_brain_leftover:
 * @names: (array length=n_slots): what is in each pocket, %NULL in an empty one
 * @counts: (array length=n_slots): how many of it
 * @n_slots: how many pockets
 * @wanted: (nullable): what is being got just now: that stays
 * @read: (nullable): the guide's step in small letters: what it speaks of stays
 *
 * What goes when the pockets are full and there is no rubble, nothing double
 * and nothing picked up in passing among it (0.116): things no step of the
 * guide takes, a second prospector, and the smaller heap of two colours of sand,
 * which melt to the same glass.  Two players carried thirty-six such stacks, and
 * every pickaxe and furnace they made fell to the ground.
 *
 * Returns: (nullable) (transfer none): the name of it in @names; %NULL: nothing
 */
const gchar *
craft_brain_leftover(
	const gchar *const *names,
	const guint        *counts,
	guint               n_slots,
	const gchar        *wanted,
	const gchar        *read
){
	static const gchar *const kinds[] = { "snow", "clay", "rapeseed", "egg", "shale_oil_residue", NULL };
	const gchar *sands[2] = { NULL, NULL };
	const gchar *prospector = NULL;
	guint heaps[2] = { 0, 0 };
	guint i;

	for (i = 0; i < n_slots; i++)
	{
		g_autofree gchar *label = NULL;
		g_autofree gchar *low = NULL;
		gint sand;

		if (names[i] == NULL || g_strcmp0(names[i], wanted) == 0)
			continue;
		if (strcmp(names[i], "prospector") == 0)
		{
			if (prospector != NULL)
				return prospector;
			prospector = names[i];
		}
		sand = (strcmp(names[i], "sand") == 0) ? 0 : (strcmp(names[i], "red_sand") == 0) ? 1 : -1;
		if (sand >= 0)
		{
			sands[sand] = names[i];
			heaps[sand] += counts[i];
		}
		if (!g_strv_contains(kinds, names[i]))
			continue;
		label = craft_recipe_humanize(names[i]);
		low = g_ascii_strdown(label, -1);
		if (read == NULL || strstr(read, low) == NULL)
			return names[i];
	}
	/* (eight of the other are glass enough for what lamps and prospectors take) */
	if (sands[0] != NULL && sands[1] != NULL && MAX(heaps[0], heaps[1]) >= 8)
		return (heaps[0] < heaps[1]) ? sands[0] : sands[1];
	return NULL;
}

/* the same, of what is carried */
static const CraftItemDef *
leftover(
	CraftClient *c,
	const gchar *wanted,
	const gchar *read
){
	const gchar *names[CRAFT_CLIENT_INV_SLOTS];
	guint counts[CRAFT_CLIENT_INV_SLOTS];
	const gchar *name;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		names[i] = (def != NULL) ? def->name : NULL;
		counts[i] = c->inv[i].count;
	}
	name = craft_brain_leftover(names, counts, CRAFT_CLIENT_INV_SLOTS, wanted, read);
	return (name != NULL) ? craft_item_registry_get(c->items, craft_item_registry_lookup(c->items, name)) : NULL;
}

/*
 * least_worth:
 *
 * In the modes with a grid, when something made did not fit: what it carries
 * that does nothing for it.  Kept are its best weapon and the guns' rounds,
 * medicine, food and drink for a day, tools, bags, wood, and what the step
 * speaks of.
 *
 * Returns: (nullable): what goes next
 */
static const CraftItemDef *
least_worth(
	CraftBrain *b
){
	/* (0.131) what its research and its works are made of goes last: on its way to
	 * bronze it threw the tin away for the copper and the copper for the tin */
	static const gchar *const works[] = { "raw_copper", "raw_tin", "raw_iron", "raw_lead", "copper_ingot", "tin_ingot", "coal", "research_desk", "furnace", NULL };
	static const gchar *const keeps[] = {
		"canister", "gasoline_canister", "jerry_can", "crowbar", "wrench", "lockpick", "keycard", "torch", "flashlight", "lantern", "stick", "car_battery",
		"steel_ingot", "iron_ingot", "copper_wire", "duct_tape", "base_core", "ear_muffs", NULL
	};
	CraftClient *c = b->control->client;
	const CraftItemDef *last = NULL;
	guint drinks = 0;
	guint meals = 0;
	guint i;

	/* (the keys in front first hold what one fights with: from the toolbar on) */
	for (i = 4; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);
		g_autofree gchar *label = (def != NULL) ? craft_recipe_humanize(def->name) : NULL;
		g_autofree gchar *low = (label != NULL) ? g_ascii_strdown(label, -1) : NULL;

		if (def == NULL || g_strcmp0(def->name, b->target) == 0 || g_strcmp0(def->name, b->getting) == 0 || g_strcmp0(def->name, b->lacks) == 0 ||
		    g_strv_contains(keeps, def->name) || is_medicine(def) || def->tool == CRAFT_TOOL_PICKAXE || def->tool == CRAFT_TOOL_AXE ||
		    /* (wood is no good at the siding, and steel for the car is) */
		    ((g_str_has_suffix(def->name, "_log") || g_str_has_suffix(def->name, "_planks")) && (b->read == NULL || strstr(b->read, "siding leaves the line") == NULL)) ||
		    strstr(def->name, "pack") != NULL || strstr(def->name, "rig") != NULL ||
		    g_str_has_prefix(def->name, "round_") || g_str_has_prefix(def->name, "shell_") || (b->read != NULL && strstr(b->read, low) != NULL))
			continue;
		if (is_drink(def) && (drinks += c->inv[i].count) <= 6)
			continue;
		if (is_meal(def) && (meals += c->inv[i].count) <= 3)
			continue;
		if (g_strv_contains(works, def->name))
		{
			last = def;
			continue;
		}
		return def;
	}
	return last;
}

/*
 * stashes:
 *
 * No room, and its train or camper beside it (0.135): what it would throw away
 * goes into the cabinets there.  Everything a train player found lay about in
 * the grass, and it made the same table nine times.
 *
 * Returns: whether it does something about it
 */
static gboolean
stashes(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	guint rv = 0;
	gint cell[3];

	if (!c->grid_on || resting(b, "cabinet") || c->train != 0 || c->vehicle != 0 || least_worth(b) == NULL ||
	    !craft_client_rv_find(c, "camper_cabinet", 20.0, &rv, cell))
		return FALSE;
	/* (one visit is good for a while: they may be full, or out of reach) */
	rest(b, "cabinet", 2 * 60 * G_USEC_PER_SEC);
	b->stashing = STASHED_AT_ONCE;
	act(b, CRAFT_BRAIN_RULE_LOOT, NULL, "use", with_string("block", "camper_cabinet"));
	return TRUE;
}

/* @def, unless that is what it was sent for last and has no whole stack of: the
 * gravel for its frac sand went out as fast as it was dug, 0.117 */
static const CraftItemDef *
not_wanted(
	CraftBrain         *b,
	const CraftItemDef *def
){
	/* (nor the fuel the step speaks of: an engine takes a canister of lubricant,
	 * and that was heavy to nobody, 0.121) */
	if (def != NULL && b->read != NULL && g_str_has_suffix(def->name, "_canister"))
	{
		g_autofree gchar *what = g_strndup(def->name, strlen(def->name) - strlen("_canister"));

		if (strstr(b->read, g_strdelimit(what, "_", ' ')) != NULL)
			return NULL;
	}
	/* (nor the seeds for its field, and the hoe: it picked seeds and threw them
	 * away for an hour and a half, 0.123) */
	if (def != NULL && g_get_monotonic_time() < b->sows_until && (g_str_has_suffix(def->name, "_seeds") || def->tool == CRAFT_TOOL_HOE) &&
	    craft_control_count(b->control, def->name) <= 64)
		return NULL;
	return (def != NULL && g_strcmp0(def->name, b->getting) == 0 && craft_control_count(b->control, def->name) <= 64) ? NULL : def;
}

/* the best weapon carried (a gun only with rounds is the game's to say: melee) */
static const CraftItemDef *
weapon(
	CraftClient *c
){
	const CraftItemDef *best = NULL;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		/* a gun is a weapon with a round in it or for it */
		if (def != NULL && c->combat != NULL && craft_combat_table_gun(c->combat, def->id) != NULL)
		{
			const CraftGunSpec *gun = craft_combat_table_gun(c->combat, def->id);
			gboolean loaded = craft_gun_data_count(c->inv[i].data) > 0;
			guint k;

			for (k = 0; k < CRAFT_CLIENT_INV_SLOTS && !loaded; k++)
			{
				const CraftAmmoSpec *a = craft_item_stack_is_empty(&c->inv[k]) ? NULL : craft_combat_table_ammo(c->combat, c->inv[k].item);

				loaded = a != NULL && g_strcmp0(a->calibre, gun->calibre) == 0;
			}
			if (loaded)
				return def;
			continue;
		}
		if (def != NULL && def->damage > 1.5 && (best == NULL || def->damage > best->damage))
			best = def;
	}
	return best;
}

/* whether a block gives something only to a pickaxe */
static gboolean
hard(
	const gchar *block
){
	return strstr(block, "stone") != NULL || g_str_has_suffix(block, "_ore") || strstr(block, "basalt") != NULL || strstr(block, "deepslate") != NULL ||
	       strstr(block, "granite") != NULL || strstr(block, "brick") != NULL;
}

/* the best tool carried for a block, by its name; NULL: the hand */
static const CraftItemDef *
tool_for(
	CraftClient *c,
	const gchar *block
){
	static const gchar *const wood[] = { "log", "plank", "wood", "crate", "chest", "shelf", "door", "fence", NULL };
	static const gchar *const soft[] = { "dirt", "sand", "grass", "gravel", "clay", "snow", "mud", "farmland", "bitumen", NULL };
	CraftToolType type = CRAFT_TOOL_PICKAXE;
	const CraftItemDef *best = NULL;
	guint i;

	for (i = 0; wood[i] != NULL; i++)
		if (strstr(block, wood[i]) != NULL)
			type = CRAFT_TOOL_AXE;
	for (i = 0; soft[i] != NULL; i++)
		if (strstr(block, soft[i]) != NULL && strstr(block, "stone") == NULL)
			type = CRAFT_TOOL_SHOVEL;
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->tool == type && (best == NULL || def->tier > best->tier))
			best = def;
	}
	return best;
}

/* how many blocks the pickaxes carried still break */
static guint
pickaxe_left(
	CraftClient *c
){
	guint left = 0;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->tool == CRAFT_TOOL_PICKAXE)
			left += (guint)MAX((gint)def->durability - (gint)c->inv[i].damage, 0);
	}
	return left;
}

/* how many blocks of @id the tools carried still break */
static guint
left_for(
	CraftClient *c,
	guint16      id
){
	guint left = 0;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->durability > 0 && craft_material_table_harvests(c->materials, id, def))
			left += (guint)MAX((gint)def->durability - (gint)c->inv[i].damage, 0);
	}
	return left;
}

/* how many points of food are carried */
static guint
larder(
	CraftClient *c
){
	guint n = 0;
	guint i;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && is_meal(def))
			n += (guint)def->food * (guint)c->inv[i].count;
	}
	return n;
}

/* the bed that stands within @within blocks, by the name of its block: a bed is
 * two, and the narrow cot one; %NULL when none does */
static const gchar *
bed_near(
	CraftBrain *b,
	gdouble     within
){
	static const gchar *const beds[] = { "bed_foot", "bed_head", "bed" };
	gint cell[3];
	guint i;

	for (i = 0; i < G_N_ELEMENTS(beds); i++)
		if (craft_control_nearest(b->control, beds[i], within, TRUE, cell))
			return beds[i];
	return NULL;
}

/* whether three sheep stand between it and a bed */
static gboolean
wants_wool(
	CraftBrain *b
){
	return craft_control_count(b->control, "wool") < 3 && craft_control_count(b->control, "bed") == 0 && bed_near(b, 16) == NULL;
}

/* how many iron ingots are the step's own and not for a pickaxe: the desk takes
 * eight at a time.  Not where the step is about that pickaxe */
static gint
ingots_kept(
	CraftBrain *b
){
	return (b->read != NULL && strstr(b->read, "iron ingots") != NULL && strstr(b->read, "ickaxe") == NULL) ? 8 : 0;
}

/* the planks carried, and those the logs carried would make */
static guint
wood_carried(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	guint n = 0;
	guint k;
	guint i;

	for (k = 0; k < 2; k++)
	{
		const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, (k == 0) ? "planks" : "logs");

		for (i = 0; m != NULL && i < m->len; i++)
			n += ((k == 0) ? 1u : 4u) * (guint)craft_control_count(b->control, g_ptr_array_index((GPtrArray *)m, i));
	}
	return n;
}

/* ── getting hold of things ──────────────────────────────────────────── */

static gboolean obtain (CraftBrain *b, CraftBrainRule rule, const gchar *item, guint count);

/*
 * makes_bed:
 *
 * One act towards a bed of the wool it has, when it has the wood as well:
 * nobody goes out for a tree at night.  Planks, a bench, that set down and the
 * bed are a handful of goes.
 *
 * Returns: whether there was something to do
 */
static gboolean
makes_bed(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	gint cell[3];
	gboolean bench;

	if (craft_control_count(b->control, "bed") > 0)
	{
		b->bed_tries = 0;
		return FALSE;
	}
	bench = craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 5, TRUE, cell);
	if (craft_control_count(b->control, "wool") < 3 || wood_carried(b) < (bench ? 3u : 7u) || resting(b, "a bed"))
		return FALSE;
	if (++b->bed_tries > 6)
	{
		b->bed_tries = 0;
		rest(b, "a bed", RESTS);
		return FALSE;
	}
	/* (planks first: with nothing but birch logs in the bag the plan was a bed of
	 * hay, and it went for the wheat, 0.98) */
	if (craft_control_count(b->control, "*_planks") < 3)
		return obtain(b, rule, "#planks", 3);
	return obtain(b, rule, "bed", 1);
}
static gboolean box_near (CraftBrain *b, gint *cell);
static gboolean under_ground (CraftClient *c);
static gboolean under_roof (CraftClient *c);
static gboolean blocked (CraftClient *c, gint x, gint y, gint z);
static void climb (CraftBrain *b, CraftBrainRule rule, const gchar *key);
static void waits (CraftBrain *b, CraftBrainRule rule);
static gboolean stranded (CraftBrain *b, CraftBrainRule rule);
static gboolean takes_along (CraftBrain *b, CraftBrainRule rule, gboolean leaving);
static void sets_down (CraftBrain *b, CraftBrainRule rule, const gchar *key, const gchar *what);
static gboolean work (CraftBrain *b, CraftBrainRule rule, const CraftRecipeEntry *e, guint runs, const gchar *out);

/* digs @count of the nearest block that gives @item; FALSE when none is about */
static gboolean
dig_for(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *key,
	const gchar    *item,
	guint           count
){
	CraftClient *c = b->control->client;
	GPtrArray *ways = craft_recipe_index_making(c->recipe_index, item);
	const gchar *best = NULL;
	gdouble best_away = G_MAXDOUBLE;
	gint cell[3];
	guint i;

	/* any of a tag's things will do */
	if (item[0] == '#')
	{
		const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, item + 1);

		for (i = 0; m != NULL && i < m->len; i++)
			if (dig_for(b, rule, key, g_ptr_array_index((GPtrArray *)m, i), count))
				return TRUE;
		return FALSE;
	}
	for (i = 0; i <= ((ways != NULL) ? ways->len : 0u); i++)
	{
		const CraftRecipeEntry *e = (ways != NULL && i < ways->len) ? g_ptr_array_index(ways, i) : NULL;
		const gchar *block = item;     /* (a block gives itself when nothing says otherwise) */
		g_autofree gchar *k = NULL;
		gdouble away;

		if (e != NULL && e->kind != CRAFT_RECIPE_KIND_DROP)
			continue;
		if (e != NULL && e->inputs->len > 0)
			block = ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name;
		/* (what it builds on, and the generators of its refinery, are no stock: it
		 * dug the ground away under its own cracker, 0.117) */
		if (b->building && (strcmp(block, "cobblestone") == 0 || strcmp(block, "combustion_generator") == 0))
			continue;
		k = g_strdup_printf("dig %s", block);
		/* (what lies open: nobody sees ore through the rock, but that there is
		 * stone below) */
		if (resting(b, k) || (!craft_control_nearest(b->control, block, 40, TRUE, cell) &&
		                      (strstr(block, "_ore") != NULL || !craft_control_nearest(b->control, block, 32, FALSE, cell))))
			continue;
		away = hypot(hypot(cell[0] - c->pos[0], cell[2] - c->pos[2]), 2.0 * (cell[1] - c->pos[1]));
		if (away < best_away)
		{
			best = block;
			best_away = away;
		}
	}
	(void)key;
	if (best == NULL)
		return FALSE;
	/* (where one lives off what others left, metal is found in warehouses: it
	 * made pickaxes that fit no pocket, to dig for iron under a city, 0.97) */
	if (c->grid_on && hard(best) && tool_for(c, best) == NULL && !(b->read != NULL && (strstr(b->read, "pickaxe") != NULL || strstr(b->read, "tone") != NULL)))
	{
		gint box[3];

		/* (only where there is something to search: a scavenger lives in the wild) */
		if (b->led || box_near(b, box))
			return FALSE;
	}
	/* what is hard gives nothing to a bare hand: a pickaxe first */
	if (hard(best) && tool_for(c, best) == NULL && g_strcmp0(item, "wooden_pickaxe") != 0)
		return !resting(b, "make wooden_pickaxe") && obtain(b, rule, "wooden_pickaxe", 1);
	/* and some of it only to a better one than that */
	{
		guint16 id = lrg_voxel_block_registry_lookup(c->registry, best);
		const CraftItemDef *with = tool_for(c, best);
		const CraftItemDef *least = (id != LRG_VOXEL_AIR && !craft_material_table_harvests(c->materials, id, with))
		                            ? craft_material_table_needs(c->materials, id, c->items) : NULL;

		if (least != NULL && g_strcmp0(item, least->name) != 0)
		{
			g_autofree gchar *k = g_strdup_printf("make %s", least->name);

			return !resting(b, k) && obtain(b, rule, least->name, 1);
		}
	}
	/* no tree grows down there: wood for a bench and two pickaxes first, before a
	 * way down to ore (0.97: the last pickaxe went at the bottom, with nothing
	 * in the bag for another, and it was four minutes up by hand) */
	if (!c->grid_on && strstr(best, "_ore") != NULL && !craft_brain_deep_down(c) && !under_ground(c) && !resting(b, "wood for below") &&
	    craft_control_nearest(b->control, best, 40, TRUE, cell) && c->pos[1] - cell[1] > 8.0 && wood_carried(b) < 10)
	{
		if (++b->wood_tries > 4)
		{
			b->wood_tries = 0;
			rest(b, "wood for below", 5 * 60 * G_USEC_PER_SEC);
		}
		else if (dig_for(b, rule, "#logs", "#logs", 4))
			return TRUE;
	}
	else if (wood_carried(b) >= 10)
		b->wood_tries = 0;
	/* a tree is not reached through the rock, by one who has no pickaxe: up
	 * first (an axe scratched at stone for a day) */
	if (strstr(best, "_log") != NULL && tool_for(c, "stone") == NULL && (craft_brain_deep_down(c) || under_ground(c)))
	{
		/* (it is on its way up, and asks what for: round and round, 0.99) */
		if (b->climbing)
			return FALSE;
		climb(b, rule, NULL);
		return TRUE;
	}
	/* off to somewhere else: its bench and furnace come along (0.98: five
	 * benches in one mine, and then no wood for a pickaxe to climb out with).
	 * Not while it looks for something to burn in that very furnace */
	if (best_away > 8.0 && g_strcmp0(key, "firing") != 0 && takes_along(b, rule, FALSE))
		return TRUE;
	{
		JsonObject *o = with_string("block", best);
		const CraftItemDef *with = tool_for(c, best);
		g_autofree gchar *k = g_strdup_printf("dig %s", best);

		/* (nobody fells a tree for one log) */
		json_object_set_int_member(o, "count", CLAMP(count, (strstr(best, "_log") != NULL) ? 4 : 1, 8));
		if (g_str_has_suffix(best, "_ore"))
			json_object_set_boolean_member(o, "vein", TRUE);
		/* (obsidian takes a dozen seconds each) */
		json_object_set_int_member(o, "seconds", strstr(json_object_get_string_member(o, "block"), "obsidian") != NULL ? 240 : 90);
		if (with != NULL)
			json_object_set_string_member(o, "with", with->name);
		g_free(b->getting);
		b->getting = g_strdup(item);
		act(b, rule, k, "dig", o);
	}
	return TRUE;
}

/* how long a thing takes in a furnace (data/smelting.yaml) */

/* whether @name is one of a recipe's inputs, or of a tag's among them */
static gboolean
goes_in(
	CraftClient     *c,
	const GPtrArray *inputs,
	const gchar     *name
){
	guint i;
	guint k;

	for (i = 0; i < inputs->len; i++)
	{
		const CraftRecipePart *part = g_ptr_array_index((GPtrArray *)inputs, i);
		const GPtrArray *m = (part->name[0] == '#') ? craft_recipe_index_tag_members(c->recipe_index, part->name + 1) : NULL;

		if (g_strcmp0(part->name, name) == 0)
			return TRUE;
		for (k = 0; m != NULL && k < m->len; k++)
			if (g_strcmp0(g_ptr_array_index((GPtrArray *)m, k), name) == 0)
				return TRUE;
	}
	return FALSE;
}

/* for how many seconds what is carried would burn, but for what is to be
 * smelted (@inputs): logs for charcoal do not light themselves */
static gdouble
burns_for(
	CraftControl    *control,
	const GPtrArray *inputs
){
	static const struct { const gchar *what; gdouble seconds; } fuels[] = {
		{ "coal", 80.0 }, { "charcoal", 80.0 }, { "*_planks", 15.0 }, { "*_log", 15.0 }, { "stick", 5.0 },
	};
	CraftClient *c = control->client;
	gdouble all = 0.0;
	guint i;
	guint k;

	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		for (k = 0; !craft_item_stack_is_empty(&c->inv[i]) && k < G_N_ELEMENTS(fuels); k++)
			if (g_pattern_match_simple(fuels[k].what, craft_item_registry_get(c->items, c->inv[i].item)->name) &&
			    !goes_in(c, inputs, craft_item_registry_get(c->items, c->inv[i].item)->name))
			{
				all += fuels[k].seconds * c->inv[i].count;
				break;
			}
	return all;
}

/* whether a block is ground that nobody laid, or what grows on it */
static gboolean
of_the_land(
	CraftClient *c,
	guint16      id
){
	static const gchar *const ground[] = { "stone", "dirt", "sand", "gravel", "clay", "mud", "sandstone", "basalt", "deepslate", "granite", "marble", "snow",
	                                       "red_sand", "moss_block", "packed_ice", "ice", "oil_shale", "fern", "poppy", "dandelion", "bluebell", "dead_bush", NULL };
	const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);

	/* (terracotta is the rock of the badlands: under fourteen blocks of it one
	 * took itself to be in somebody's house, and sat there all night, 0.101) */
	return name != NULL && (g_strv_contains(ground, name) || g_str_has_suffix(name, "grass") || g_str_has_suffix(name, "_ore") || g_str_has_suffix(name, "terracotta"));
}

/* whether the block there is a trunk or a crown */
static gboolean
of_a_tree(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	const gchar *name = lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z));

	return name != NULL && (strstr(name, "leaves") != NULL || g_str_has_suffix(name, "_log"));
}

/* whether it stands under the open sky on such ground */
static gboolean
on_the_land(
	CraftClient *c
){
	return !under_roof(c) &&
	       of_the_land(c, lrg_voxel_world_get_voxel(c->world, (gint)floor(c->pos[0]), (gint)floor(c->pos[1] - 0.2), (gint)floor(c->pos[2])));
}

/*
 * sets_down:
 *
 * Puts its bench or its furnace down.  In a stair or a tunnel of its own there
 * may be no ground free for it (0.98: "no free ground", with the bench and the
 * sticks in the bag, and then four minutes up by hand): a niche in the wall is
 * dug first, and one that has run full of water does as well.
 */
static void
sets_down(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *key,
	const gchar    *what
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	CraftClient *c = b->control->client;
	JsonObject *o;
	gint cell[3];
	guint nth = 0;
	guint pass;
	guint i;

	/* (under the lid of a night's hole there is no more room than in a mine: the
	 * bench would go nowhere, and no pickaxe was made all night, 0.101) */
	if (!(craft_brain_deep_down(c) || under_ground(c) || craft_brain_shut_in(c)))
	{
		act(b, rule, key, "place", with_string("with", what));
		return;
	}
	/* (free ground it cannot get the crosshair on is none either) */
	if (!resting(b, "free ground") && craft_control_room_for(c, LRG_VOXEL_AIR, &nth, cell))
	{
		act(b, rule, "free ground", "place", with_string("with", what));
		return;
	}
	/* first a cell that is open, then one of rock, that at the height of the
	 * eyes: into one at the feet the crosshair does not get from close by (0.105) */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < 8; i++)
		{
			gint x = (gint)floor(c->pos[0]) + side[i % 4u][0];
			gint y = (gint)floor(c->pos[1] + 0.05) + (gint)((pass == 0) ? i / 4u : 1u - i / 4u);
			gint z = (gint)floor(c->pos[2]) + side[i % 4u][1];
			guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);
			const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);
			gboolean open = id == LRG_VOXEL_AIR || (name != NULL && g_str_has_prefix(name, "water"));

			if (!blocked(c, x, y - 1, z) || (pass == 0 ? !open : (open || !blocked(c, x, y, z) || !of_the_land(c, id))))
				continue;
			o = json_object_new();
			json_object_set_double_member(o, "x", x);
			json_object_set_double_member(o, "y", y);
			json_object_set_double_member(o, "z", z);
			if (pass == 0)
				json_object_set_string_member(o, "with", what);
			else
			{
				const CraftItemDef *with = tool_for(c, name);

				if (with != NULL)
					json_object_set_string_member(o, "with", with->name);
				json_object_set_double_member(o, "seconds", 25.0);
			}
			act(b, rule, key, (pass == 0) ? "place" : "dig", o);
			return;
		}
	act(b, rule, key, "place", with_string("with", what));
}

/*
 * takes_along:
 *
 * The bench and the furnace it put down go with it (0.97): it left one behind
 * at every stop, and the wood of a whole tree with them.
 *
 * @leaving: it does not come back here (0.118).  What it has just picked up it
 * lets stand for a while, or it would set it down and pick it up for ever; on
 * its way out that left the bench at the bottom of the mine, and without wood
 * for another it scratched itself up a hundred blocks by hand.
 *
 * Returns: whether it picks one up
 */
static gboolean
takes_along(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gboolean        leaving
){
	static const gchar *const own[] = { "crafting_table", "furnace", "bed", "research_desk" };
	CraftClient *c = b->control->client;
	gint cell[3];
	guint i;

	/* (what stands in a house is somebody's) */
	if (under_roof(c))
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(own); i++)
	{
		/* (a bed is two blocks, each by its own name) */
		const gchar *block = (i == 2) ? bed_near(b, 5) : own[i];
		const CraftItemDef *with = (block != NULL) ? tool_for(c, block) : NULL;
		g_autofree gchar *k = g_strdup_printf("take %s", own[i]);
		g_autofree gchar *hard = g_strdup_printf("no taking %s", own[i]); /* (it tried, and could not) */
		JsonObject *o;

		/* (0.110: four desks for five things it studied, and the wood of the last
		 * was that of the pickaxe to climb out with.  Not one that is at work,
		 * that has something in it, or that has its wire) */
		if (i == 3 && (resting(b, "studying") || b->dark || b->leftover || b->emptying || b->fed_node >= 0 ||
		               craft_control_nearest(b->control, "cable", 6, FALSE, cell)))
			continue;
		/* (a furnace needs a pickaxe, or nothing is left of it) */
		if (block == NULL || (resting(b, k) && !leaving) || resting(b, hard) || (i == 1 && b->kiln_on) || craft_control_count(b->control, own[i]) > 0 || (i == 1 && (with == NULL || with->tool != CRAFT_TOOL_PICKAXE)) ||
		    !craft_control_nearest(b->control, block, 5, TRUE, cell))
			continue;
		rest(b, k, RESTS / 2);
		o = with_string("block", block);
		json_object_set_int_member(o, "count", 1);
		json_object_set_double_member(o, "seconds", 20.0);
		if (with != NULL)
			json_object_set_string_member(o, "with", with->name);
		act(b, rule, hard, "dig", o);
		return TRUE;
	}
	return FALSE;
}

/*
 * fetches_bed:
 *
 * The bed it slept in goes back into the bag, from where it was set down
 * (0.103): it was looked for five blocks around, the bench came first, and
 * from beside that it was out of reach.  The next two nights it sat in a hole.
 *
 * Returns: whether it goes for it
 */
static gboolean
fetches_bed(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	JsonObject *o;
	guint16 id;
	const gchar *name;

	if (!b->has_cot)
		return FALSE;
	id = lrg_voxel_world_get_voxel(c->world, b->cot[0], b->cot[1], b->cot[2]);
	name = (id != LRG_VOXEL_AIR) ? lrg_voxel_block_registry_get_name(c->registry, id) : NULL;
	/* (it has it, somebody else has, or it is far behind by now) */
	if (craft_control_count(b->control, "bed") > 0 || name == NULL || !g_str_has_prefix(name, "bed") || b->cot_tries >= 3 ||
	    hypot(b->cot[0] - c->pos[0], b->cot[2] - c->pos[2]) > 48.0)
	{
		b->has_cot = FALSE;
		return FALSE;
	}
	if (resting(b, "my bed"))
		return FALSE;
	b->cot_tries++;
	rest(b, "my bed", 5 * G_USEC_PER_SEC);
	o = json_object_new();
	json_object_set_double_member(o, "x", b->cot[0]);
	json_object_set_double_member(o, "y", b->cot[1]);
	json_object_set_double_member(o, "z", b->cot[2]);
	json_object_set_double_member(o, "seconds", 40.0);
	act(b, rule, "my bed", "dig", o);
	return TRUE;
}

/*
 * lies_open:
 *
 * Whether some of @item comes of blocks that lie in no layer, like a seep of
 * oil: it is looked for up here.  It dug to y -27 after oil shale, and
 * starved (0.98).  What is put together of other things does not count: a
 * circuit board comes out of a security core as well, and for one of those it
 * walked about a whole day instead of going for the gold (0.108).
 */
static gboolean
lies_open(
	CraftClient *c,
	const gchar *item
){
	GPtrArray *ways = craft_recipe_index_making(c->recipe_index, item);
	guint i;
	guint k;

	for (i = 0; ways != NULL && i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);

		if (e->kind == CRAFT_RECIPE_KIND_SHAPED || e->kind == CRAFT_RECIPE_KIND_SHAPELESS)
			return FALSE;
	}
	for (i = 0; ways != NULL && i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);

		if (e->kind == CRAFT_RECIPE_KIND_DROP && e->inputs->len > 0)
		{
			GPtrArray *found = craft_recipe_index_making(c->recipe_index, ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name);
			gboolean layer = FALSE;

			for (k = 0; found != NULL && k < found->len; k++)
				layer |= ((const CraftRecipeEntry *)g_ptr_array_index(found, k))->kind == CRAFT_RECIPE_KIND_FOUND &&
				         g_str_has_prefix(((const CraftRecipeEntry *)g_ptr_array_index(found, k))->note, "overworld: y ");
			if (!layer)
				return TRUE;
		}
	}
	return FALSE;
}

/*
 * passes_ore:
 *
 * Metal and coal that lie open beside the tunnel, before it digs on (0.104):
 * all of it is wanted within the hour, and the looking is what takes long.
 *
 * Returns: whether it digs some
 */
static gboolean
passes_ore(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	static const struct { const gchar *ore; const gchar *raw; const gchar *done; gint most; } next[] =
	{
		{ "iron_ore", "raw_iron", "iron_ingot", 24 }, { "copper_ore", "raw_copper", "copper_ingot", 24 },
		{ "tin_ore", "raw_tin", "tin_ingot", 4 }, { "coal_ore", "coal", NULL, 16 }
	};
	CraftClient *c = b->control->client;
	gint cell[3];
	gboolean dug = FALSE;
	guint i;

	/* (a pickaxe for it may be what is dug for: not round and round) */
	if (b->passing || (!craft_brain_deep_down(c) && !under_ground(c)))
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(next) && !dug; i++)
	{
		gint has = craft_control_count(b->control, next[i].raw) + ((next[i].done != NULL) ? craft_control_count(b->control, next[i].done) : 0);

		b->passing = TRUE;
		dug = has < next[i].most && craft_control_nearest(b->control, next[i].ore, 9, TRUE, cell) && dig_for(b, rule, next[i].raw, next[i].raw, 1);
		b->passing = FALSE;
	}
	return dug;
}

/* whether it stands where every way down led into water or an old shaft a
 * while ago (0.120): in the open, since from below another way may lead on */
static gboolean
on_spoilt_ground(
	CraftBrain *b
){
	CraftClient *c = b->control->client;

	return resting(b, "spoilt ground") && !craft_brain_deep_down(c) && !under_ground(c) &&
	       hypot(c->pos[0] - b->spoilt[0], c->pos[2] - b->spoilt[1]) < SPOILT_REACH;
}

/* gives the ground it stands on up for ten minutes: its works stand between
 * four lakes, and it came back to them for an hour */
static void
spoils_ground(
	CraftBrain *b
){
	CraftClient *c = b->control->client;

	b->spoilt[0] = c->pos[0];
	b->spoilt[1] = c->pos[2];
	b->mine_failed = 0;
	rest(b, "spoilt ground", 10 * 60 * (gint64)G_USEC_PER_SEC);
	note(b, "no dry way down here: it looks for ore elsewhere");
}

/*
 * mine_towards:
 *
 * An ore that is nowhere in sight lies deeper (0.97).  The recipe book says
 * how deep ("overworld: y -240 to 24"): a stair down to there, a dozen blocks
 * at a time, and once that deep a tunnel onward, looking about after each.
 *
 * Returns: whether it digs on
 */
static gboolean
mine_towards(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *item
){
	CraftClient *c = b->control->client;
	GPtrArray *ways = craft_recipe_index_making(c->recipe_index, item);
	gboolean open;
	guint i;
	guint k;

	if (c->grid_on || resting(b, "mine") || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	if (on_spoilt_ground(b))
		return FALSE;
	open = lies_open(c, item);
	if (passes_ore(b, rule))
		return TRUE;
	for (i = 0; ways != NULL && i < ways->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);
		const gchar *ore = (e->kind == CRAFT_RECIPE_KIND_DROP && e->inputs->len > 0) ? ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name : NULL;
		GPtrArray *found = (ore != NULL) ? craft_recipe_index_making(c->recipe_index, ore) : NULL;

		for (k = 0; found != NULL && k < found->len; k++)
		{
			const CraftRecipeEntry *f = g_ptr_array_index(found, k);
			static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
			const gint *way;
			gint low = 0;
			gint high = 0;
			gint y = (gint)floor(c->pos[1]);
			gint aim;
			guint16 id = lrg_voxel_block_registry_lookup(c->registry, ore);
			const CraftItemDef *with = tool_for(c, ore);
			gboolean below;
			guint turn;
			JsonObject *o;

			if (f->kind != CRAFT_RECIPE_KIND_FOUND || sscanf(f->note, "overworld: y %d to %d", &low, &high) != 2)
				continue;
			if (open && high < (gint)floor(c->pos[1]) - 60)
				continue;
			if (id == LRG_VOXEL_AIR)
				return FALSE;
			/* not without what breaks it: that is made first */
			if (!craft_material_table_harvests(c->materials, id, with))
			{
				const CraftItemDef *least = craft_material_table_needs(c->materials, id, c->items);
				g_autofree gchar *made = (least != NULL) ? g_strdup_printf("make %s", least->name) : NULL;

				return least != NULL && g_strcmp0(least->name, item) != 0 && !resting(b, made) && craft_control_count(b->control, least->name) == 0 &&
				       obtain(b, rule, least->name, 1);
			}
			/* (0.108) nor with the last of what breaks it: its iron pickaxe had one
			 * block left in it when it set out for gold, forty blocks down */
			if (left_for(c, id) < SPENT)
			{
				const CraftItemDef *least = craft_material_table_needs(c->materials, id, c->items);
				g_autofree gchar *made = (least != NULL) ? g_strdup_printf("make %s", least->name) : NULL;

				if (least != NULL && g_strcmp0(least->name, item) != 0 && !resting(b, made) && !resting(b, "fresh pickaxe"))
				{
					/* (without a pause between the bench and what is made at it: it put
					 * the bench down and packed it up again, and went on without, 0.114) */
					if (++b->fresh_goes <= 12 && obtain(b, rule, least->name, (guint)craft_control_count(b->control, least->name) + 1))
						return TRUE;
					b->fresh_goes = 0;
					rest(b, "fresh pickaxe", RESTS / 3);
				}
			}
			else
				b->fresh_goes = 0;
			/* a stair begins on open, natural ground: not in somebody's kitchen */
			below = craft_brain_deep_down(c) || under_ground(c) || craft_brain_shut_in(c);
			if (!below && !on_the_land(c))
				return FALSE;
			/* (its bench before the kit, or another is made for that) */
			if (takes_along(b, rule, FALSE))
				return TRUE;
			/* no wood grows below: handles for two more pickaxes and a bench to
			 * make them at go down as well.  One wore its last out and scratched
			 * its way up through the rock with a cable in its hand (0.97) */
			if (!below && !resting(b, "kit for below"))
			{
				const gchar *lacks = (craft_control_count(b->control, "stick") < 4) ? "stick" :
				                     (craft_control_count(b->control, "crafting_table") == 0) ? "crafting_table" :
				                     /* (and for three benches and pickaxes after those) */
				                     (wood_carried(b) < 16) ? "#logs" : NULL;

				if (lacks != NULL)
				{
					if (++b->kit > 8)
					{
						b->kit = 0;
						rest(b, "kit for below", 5 * 60 * G_USEC_PER_SEC);
					}
					else if (obtain(b, rule, lacks, strcmp(lacks, "crafting_table") == 0 ? 1 : 4))
						return TRUE;
				}
				else
					b->kit = 0;
			}
			/* some way into its layer, where there is more of it than at its rim;
			 * and where that reaches above the ground, into the rock at least */
			aim = high - MIN(24, (high - low) / 3);
			if (!craft_brain_deep_down(c))
				aim = MAX(MIN(aim, y - 12), low);
			/* (the first way of the four that leads into no lake; with water
			 * all round, elsewhere: it dug into one lake from every side for
			 * half an hour, 0.101) */
			way = NULL;
			for (turn = 0; turn < 4 && way == NULL; turn++)
			{
				const gint *s = side[b->mined / 6u % 4u];
				gint to[3] = { (gint)floor(c->pos[0]) + s[0] * 14, (y > aim) ? MAX(y - 12, aim) : y, (gint)floor(c->pos[2]) + s[1] * 14 };

				/* (nor to a place it has dug out already: nothing is there) */
				if (craft_control_dry_way(c, to) &&
				    (below || lrg_voxel_world_get_voxel(c->world, to[0], to[1], to[2]) != LRG_VOXEL_AIR))
					way = s;
				else
					b->mined += 6u - b->mined % 6u;
			}
			if (way == NULL)
			{
				if (!below)
					spoils_ground(b);
				rest(b, "mine", RESTS / 9);
				return FALSE;
			}
			b->mined++;
			o = json_object_new();
			json_object_set_double_member(o, "x", floor(c->pos[0]) + way[0] * 14);
			json_object_set_double_member(o, "y", (y > aim) ? MAX(y - 12, aim) : y);
			json_object_set_double_member(o, "z", floor(c->pos[2]) + way[1] * 14);
			/* (gravel gives way to the bare hand, and there may be no tool at all) */
			if (with != NULL)
				json_object_set_string_member(o, "with", with->name);
			json_object_set_double_member(o, "seconds", 90.0);
			act(b, rule, "mine", "dig", o);
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * stocks_up:
 *
 * One act towards the metal and coal the next steps take, for somebody who is
 * under the ground with time on their hands: a night is nine minutes, and the
 * research after it wants two dozen of each (0.101).
 * @seen: whether it also goes for what lies open near by.  Not out of a night's
 * hole: that may lie on the grass, among the zombies.
 * @down: whether it digs for what is not in sight.
 *
 * Returns: whether there was something to do
 */
static gboolean
stocks_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gboolean        seen,
	gboolean        down
){
	/* (sixteen of copper are what electricity takes) */
	static const struct { const gchar *raw; const gchar *done; gint most; } next[] =
	{
		{ "raw_copper", "copper_ingot", 8 }, { "raw_tin", "tin_ingot", 4 }, { "raw_iron", "iron_ingot", 9 },
		{ "coal", NULL, 16 }, { "raw_copper", "copper_ingot", 16 }, { "raw_iron", "iron_ingot", 24 }, { "raw_copper", "copper_ingot", 24 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(next); i++)
	{
		gint has = craft_control_count(b->control, next[i].raw) + ((next[i].done != NULL) ? craft_control_count(b->control, next[i].done) : 0);

		if (has < next[i].most && ((seen && dig_for(b, rule, next[i].raw, next[i].raw, 2)) || (down && mine_towards(b, rule, next[i].raw))))
			return TRUE;
	}
	return FALSE;
}

/*
 * at_the_pump:
 *
 * An empty canister to a pump that is about and was not tried yet: each has
 * one kind of fuel, and the one beside it the other (0.97).
 *
 * Returns: whether it goes to one
 */
static gboolean
at_the_pump(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	JsonArray *a;
	gboolean goes = FALSE;
	guint i;

	if (craft_control_count(b->control, "canister") == 0)
		return FALSE;
	a = craft_control_find(b->control, "fuel_pump", 48, 12);
	for (i = 0; i < json_array_get_length(a) && !goes; i++)
	{
		JsonObject *found = json_array_get_object_element(a, i);
		JsonArray *at = json_object_has_member(found, "cell") ? json_object_get_array_member(found, "cell") : NULL;
		g_autofree gchar *k = NULL;
		JsonObject *o;

		if (at == NULL || json_array_get_length(at) < 3)
			continue;
		k = g_strdup_printf("pump %.0f %.0f %.0f", json_array_get_double_element(at, 0), json_array_get_double_element(at, 1),
		                    json_array_get_double_element(at, 2));
		if (resting(b, k))
			continue;
		o = with_string("with", "canister");
		json_object_set_double_member(o, "x", json_array_get_double_element(at, 0));
		json_object_set_double_member(o, "y", json_array_get_double_element(at, 1));
		json_object_set_double_member(o, "z", json_array_get_double_element(at, 2));
		/* (not this one again for ten minutes) */
		rest(b, k, 600 * G_USEC_PER_SEC);
		act(b, rule, NULL, "use", o);
		goes = TRUE;
	}
	json_array_unref(a);
	return goes;
}

static gboolean
pipe_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *what
);

static gboolean
blocked(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
);

static gboolean
box_near(
	CraftBrain *b,
	gint       *cell
);

static void
loot(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *cell
);

static gboolean
knows_well(
	CraftBrain *b
);

static gboolean
walks_to(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gdouble         x,
	gdouble         z,
	gdouble         within
);

static gboolean
wire_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *what
);

static gboolean
sleeps(
	CraftBrain     *b,
	CraftBrainRule  rule
);

static void
waits_by(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *at
);

/*
 * own_at:
 *
 * Where the guide's marker leads, when that is back to a @block of the
 * player's own (0.115).  What it remembered itself was gone with every new
 * start, and it looked for its refinery over the hills for an hour.
 *
 * Returns: whether it leads to one
 */
static gboolean
own_at(
	CraftBrain  *b,
	const gchar *block,
	gdouble     *x,
	gdouble     *z
){
	const gchar *own;
	gboolean there;

	if (b->control->client->guide == NULL)
		return FALSE;
	g_variant_get(b->control->client->guide, "(&s&s&s&suuubddb&s)", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, x, z, &there, &own);
	return there && strcmp(own, block) == 0 && isfinite(*x) && isfinite(*z);
}

/*
 * puts_up_rod:
 *
 * A lightning rod by its refinery (0.122): a bolt took the pump, the refinery
 * and two generators, and it never found out.  Out of three copper it has;
 * none is mined for it.
 *
 * Returns: whether it does something about it
 */
static gboolean
puts_up_rod(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *at
){
	CraftClient *c = b->control->client;
	gint rod[3];
	JsonObject *o;
	guint i;

	if (resting(b, "rod") || craft_control_nearest(b->control, "lightning_rod", 20, FALSE, rod))
		return FALSE;
	if (craft_control_count(b->control, "lightning_rod") == 0)
	{
		if (craft_control_count(b->control, "copper_ingot") < 3 || !obtain(b, rule, "lightning_rod", 1))
		{
			rest(b, "rod", RESTS);
			return FALSE;
		}
		return TRUE;
	}
	/* (three blocks from it, on the ground and under the open sky) */
	for (i = 0; i < 24; i++)
	{
		const gdouble a = i * G_PI / 12.0;
		gint x = at[0] + (gint)floor(4.0 * cos(a) + 0.5);
		gint z = at[2] + (gint)floor(4.0 * sin(a) + 0.5);
		gint y;
		gint up;

		for (y = at[1] + 2; y > at[1] - 3 && !blocked(c, x, y - 1, z); y--)
			;
		if (blocked(c, x, y, z) || !blocked(c, x, y - 1, z) || !of_the_land(c, lrg_voxel_world_get_voxel(c->world, x, y - 1, z)))
			continue;
		for (up = y + 1; up < y + 24 && lrg_voxel_world_get_voxel(c->world, x, up, z) == LRG_VOXEL_AIR; up++)
			;
		if (up < y + 24)
			continue;
		o = with_string("with", "lightning_rod");
		json_object_set_double_member(o, "x", x);
		json_object_set_double_member(o, "y", y);
		json_object_set_double_member(o, "z", z);
		rest(b, "rod", RESTS / 3);
		act(b, rule, NULL, "place", o);
		return TRUE;
	}
	rest(b, "rod", 5 * RESTS);
	return FALSE;
}

/*
 * rebuilds:
 *
 * The refinery is not there any more (0.122: lightning, or a zombie with a
 * bomb): a new one beside the pump, and a new pump where that is gone too.
 *
 * Returns: whether it does something about it
 */
static gboolean
rebuilds(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	gint cell[3];

	if (!b->has_site || resting(b, "rebuild"))
		return FALSE;
	if (hypot(b->site[0] - c->pos[0], b->site[1] - c->pos[2]) > 12.0)
	{
		if (hypot(b->site[0] - c->pos[0], b->site[1] - c->pos[2]) < OWN_FAR && !resting(b, "to the well") && walks_to(b, rule, b->site[0], b->site[1], 6.0))
			return TRUE;
		rest(b, "rebuild", RESTS);
		return FALSE;
	}
	if (craft_control_nearest(b->control, "refinery", 24, FALSE, cell))
		return FALSE;
	/* (the pump stood two blocks from it, over the oil: any of the cells there) */
	if (!craft_control_nearest(b->control, "pumpjack", 24, FALSE, b->well))
	{
		guint i;

		if (craft_control_count(b->control, "pumpjack") == 0)
		{
			note(b, "its pump is gone: another");
			if (obtain(b, rule, "pumpjack", 1))
				return TRUE;
			rest(b, "rebuild", RESTS);
			return FALSE;
		}
		for (i = 0; i < 4; i++)
		{
			gint x = (gint)floor(b->site[0]) + beside[i][0] * 2;
			gint z = (gint)floor(b->site[1]) + beside[i][1] * 2;
			const guint16 pipe = lrg_voxel_block_registry_lookup(c->registry, "pipe");
			gint y = (gint)floor(c->pos[1]) + 12;
			JsonObject *o;

			/* (where a pipe still leads to, at whatever height that lies) */
			for (; y > (gint)c->pos[1] - 12 && lrg_voxel_world_get_voxel(c->world, x - beside[i][0], y, z - beside[i][1]) != pipe; y--)
				;
			if (y <= (gint)c->pos[1] - 12 || blocked(c, x, y, z) || !blocked(c, x, y - 1, z))
				continue;
			if (craft_brain_deep_down(c) || under_ground(c))
			{
				climb(b, rule, "surface");
				return TRUE;
			}
			b->well[0] = x;
			b->well[1] = y;
			b->well[2] = z;
			b->has_well = TRUE;
			o = with_string("with", "pumpjack");
			json_object_set_double_member(o, "x", x);
			json_object_set_double_member(o, "y", y);
			json_object_set_double_member(o, "z", z);
			act(b, rule, "rebuild", "place", o);
			return TRUE;
		}
		note(b, "no place left for its pump");
		rest(b, "rebuild", RESTS);
		return FALSE;
	}
	b->has_well = TRUE;
	return pipe_up(b, rule, "refinery");
}

/*
 * at_the_refinery:
 *
 * Fuel out of its own refinery (0.113): the canisters for it, the way there,
 * its window set to the fuel that is wanted, and one after another held to it.
 * It wandered over the hills for
 * an hour with the two it had been asked for in its own tanks.
 *
 * Returns: whether it does something about it
 */
static gboolean
at_the_refinery(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *item
){
	CraftClient *c = b->control->client;
	JsonObject *o;
	gint at[3];
	gint cans = craft_control_count(b->control, "canister");
	gboolean near;
	gboolean own;
	gdouble x = 0.0;
	gdouble z = 0.0;

	if (c->grid_on || resting(b, "refinery") || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	near = craft_control_nearest(b->control, "refinery", 32, TRUE, at);
	own = !near && own_at(b, "refinery", &x, &z);
	if (!near && !own && rebuilds(b, rule))
		return TRUE;
	if (!near && !own && !knows_well(b))
		return FALSE;
	/* (filled ones are gone from the bag: something comes out of it) */
	if (cans != b->cans)
		b->can_goes = 0;
	b->cans = cans;
	if (cans == 0)
	{
		if (!resting(b, "canisters") && obtain(b, rule, "canister", 4))
			return TRUE;
		rest(b, "canisters", RESTS);
		return FALSE;
	}
	if (own)
	{
		/* (an enemy on the way: on with it after the fight, not off somewhere) */
		if (resting(b, "to the well") && ((b->broken_off > 0 && b->broken_off < 5) || (b->lowered > 0 && b->lowered < 8)))
		{
			b->next = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
			return TRUE;
		}
		if (hypot(x - c->pos[0], z - c->pos[2]) < OWN_FAR && !resting(b, "to the well") && walks_to(b, rule, x, z, 6.0))
			return TRUE;
		rest(b, "refinery", 3 * RESTS);
		return FALSE;
	}
	if (!near)
	{
		if (hypot(b->well[0] - c->pos[0], b->well[2] - c->pos[2]) < 600.0 && !resting(b, "to the well") &&
		    walks_to(b, rule, b->well[0] + 0.5, b->well[2] + 0.5, 6.0))
			return TRUE;
		/* (there, and none stands there) */
		rest(b, "refinery", 3 * RESTS);
		return FALSE;
	}
	if (puts_up_rod(b, rule, at))
		return TRUE;
	/* (it runs dry when its generator does, and that is seen to by the way) */
	if (++b->can_goes > 40)
	{
		b->can_goes = 0;
		rest(b, "refinery", 5 * 60 * G_USEC_PER_SEC);
		return FALSE;
	}
	if (b->can_goes % 6u == 5u && wire_up(b, rule, "refinery"))
		return TRUE;
	if (resting(b, "a can full"))
	{
		waits_by(b, rule, at);
		return TRUE;
	}
	/* (what it is to fill them with; the window opens to a hand without one) */
	if (!resting(b, "tap"))
	{
		guint i;

		for (i = 0; i < CRAFT_INVENTORY_PLAYER_SIZE; i++)
		{
			const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

			/* (no block either: a pipe is laid against it) */
			if (def == NULL || def->block != LRG_VOXEL_AIR || g_str_has_suffix(def->name, "canister") || strcmp(def->name, "jerry_can") == 0)
				continue;
			rest(b, "tap", 60 * G_USEC_PER_SEC);
			g_free(b->tap);
			b->tap = g_strdup_printf("Fill: %.*s", (gint)(strlen(item) - strlen("_canister")), item);
			g_strdelimit(b->tap, "_", ' ');
			b->tapping = TRUE;
			o = with_string("with", def->name);
			json_object_set_double_member(o, "x", at[0]);
			json_object_set_double_member(o, "y", at[1]);
			json_object_set_double_member(o, "z", at[2]);
			act(b, rule, NULL, "use", o);
			return TRUE;
		}
	}
	rest(b, "a can full", 8 * G_USEC_PER_SEC);
	o = with_string("with", "canister");
	json_object_set_double_member(o, "x", at[0]);
	json_object_set_double_member(o, "y", at[1]);
	json_object_set_double_member(o, "z", at[2]);
	act(b, rule, NULL, "use", o);
	return TRUE;
}

/*
 * quench:
 *
 * One act towards @what, obsidian or magma, where none is about: to the lava
 * pool the guide's marker leads to, for obsidian with a bucket of water, and
 * that over the lava (0.97).  It roamed for it, and none lies about anywhere.
 *
 * Returns: whether there was something to do
 */
static gboolean
quench(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *what
){
	CraftClient *c = b->control->client;
	const gboolean pour = strcmp(what, "obsidian") == 0;
	gdouble away;
	JsonObject *o;
	gint at[3];

	if (!pour && strcmp(what, "magma") != 0)
		return FALSE;
	/* (another step may want more of it, when the marker is gone) */
	if (c->guide != NULL)
	{
		const gchar *text;
		gdouble x;
		gdouble z;
		gboolean there;

		g_variant_get(c->guide, "(&s&s&s&suuubddb&s)", NULL, NULL, &text, NULL, NULL, NULL, NULL, NULL, &x, &z, &there, NULL);
		if (there && strstr(text, "lava pool") != NULL)
		{
			b->pool_known = TRUE;
			b->pool[0] = x;
			b->pool[1] = z;
		}
	}
	if (pour && craft_control_count(b->control, "water_bucket") == 0)
	{
		if (craft_control_count(b->control, "bucket") == 0)
			return obtain(b, rule, "bucket", 1);
		if (resting(b, "fill bucket") || !craft_control_nearest(b->control, "water", 48, TRUE, at))
			return FALSE;
		o = with_string("block", "water");
		json_object_set_string_member(o, "with", "bucket");
		act(b, rule, "fill bucket", "use", o);
		return TRUE;
	}
	/* (that of the pool: not what somebody keeps in a basin for a generator) */
	if (pour && !resting(b, "quench") && craft_control_nearest(b->control, "lava", 32, TRUE, at) &&
	    (!b->pool_known || hypot(at[0] - b->pool[0], at[2] - b->pool[1]) < 24.0))
	{
		o = with_string("block", "lava");
		json_object_set_string_member(o, "with", "water_bucket");
		act(b, rule, "quench", "use", o);
		return TRUE;
	}
	away = hypot(b->pool[0] - c->pos[0], b->pool[1] - c->pos[2]);
	/* (over hill and dale it takes more than one go: on while it gets nearer) */
	if (away < b->pool_away - 16.0)
		g_hash_table_remove(b->rests, "to the pool");
	if (!b->pool_known || resting(b, "to the pool") || away < 8.0)
		return FALSE;
	b->pool_away = away;
	o = json_object_new();
	json_object_set_double_member(o, "x", b->pool[0]);
	json_object_set_double_member(o, "z", b->pool[1]);
	json_object_set_double_member(o, "within", 6.0);
	json_object_set_double_member(o, "seconds", 180.0);
	json_object_set_boolean_member(o, "dig", TRUE);
	act(b, rule, "to the pool", "walk", o);
	return TRUE;
}

/*
 * to_the_seep:
 *
 * One act towards the oil seep the guide's marker leads to (0.99), when that is
 * what @item is dug from.
 *
 * Returns: whether it goes there
 */
static gboolean
to_the_seep(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *item
){
	CraftClient *c = b->control->client;
	const gchar *text;
	gdouble x;
	gdouble z;
	gdouble away;
	gboolean there;
	JsonObject *o;

	if (c->guide == NULL || strcmp(item, "bitumen") != 0)
		return FALSE;
	g_variant_get(c->guide, "(&s&s&s&suuubddb&s)", NULL, NULL, &text, NULL, NULL, NULL, NULL, NULL, &x, &z, &there, NULL);
	if (!there || strstr(text, "Oil seeps") == NULL)
		return FALSE;
	away = hypot(x - c->pos[0], z - c->pos[2]);
	/* (another seep, or nearer than last time: on at once) */
	if (x != b->seep[0] || z != b->seep[1] || away < b->seep_away - 16.0)
		g_hash_table_remove(b->rests, "to the seep");
	if (resting(b, "to the seep"))
		return FALSE;
	/* (near enough to see how high it is: that very block.  The marker has no
	 * height, and one stood in a cave below it and went to and fro) */
	if (away < 32.0)
	{
		guint16 seep = lrg_voxel_block_registry_lookup(c->registry, "oil_seep");
		const CraftItemDef *with = tool_for(c, "oil_seep");
		gint y;

		for (y = c->max_y; seep != LRG_VOXEL_AIR && y >= c->min_y; y--)
			if (lrg_voxel_world_get_voxel(c->world, (gint)floor(x), y, (gint)floor(z)) == seep)
			{
				b->seep[0] = x;
				b->seep[1] = z;
				b->seep_away = away;
				o = json_object_new();
				json_object_set_double_member(o, "x", floor(x));
				json_object_set_double_member(o, "y", y);
				json_object_set_double_member(o, "z", floor(z));
				json_object_set_double_member(o, "seconds", 90.0);
				if (with != NULL)
					json_object_set_string_member(o, "with", with->name);
				act(b, rule, "to the seep", "dig", o);
				return TRUE;
			}
	}
	if (away < 6.0)
		return FALSE;
	/* (out of the mine first, as walks_to() has it: "no way there" from forty
	 * blocks down, and it dug about there for half an hour, 0.109) */
	if ((craft_brain_deep_down(c) || under_ground(c)) && !resting(b, "surface"))
	{
		climb(b, rule, "surface");
		return TRUE;
	}
	b->seep[0] = x;
	b->seep[1] = z;
	b->seep_away = away;
	o = json_object_new();
	json_object_set_double_member(o, "x", x);
	json_object_set_double_member(o, "z", z);
	json_object_set_double_member(o, "within", 4.0);
	json_object_set_double_member(o, "seconds", 180.0);
	json_object_set_boolean_member(o, "dig", TRUE);
	act(b, rule, "to the seep", "walk", o);
	return TRUE;
}

/*
 * obtain:
 *
 * One act towards having @count more of @item: what is missing of its raw
 * materials is dug, then whatever step of its making is ready is done.
 */
/* a furnace near @by that is not that one; FALSE: there is none */
static gboolean
other_furnace(
	CraftBrain *b,
	const gint *by,
	gint       *cell
){
	CraftClient *c = b->control->client;
	guint16 id = lrg_voxel_block_registry_lookup(c->registry, "furnace");
	gint d[3];

	for (d[1] = -2; id != LRG_VOXEL_AIR && d[1] <= 2; d[1]++)
		for (d[2] = -5; d[2] <= 5; d[2]++)
			for (d[0] = -5; d[0] <= 5; d[0]++)
			{
				if ((d[0] == 0 && d[1] == 0 && d[2] == 0) || lrg_voxel_world_get_voxel(c->world, by[0] + d[0], by[1] + d[1], by[2] + d[2]) != id)
					continue;
				cell[0] = by[0] + d[0];
				cell[1] = by[1] + d[1];
				cell[2] = by[2] + d[2];
				return TRUE;
			}
	return FALSE;
}

/* whether a second furnace beside the one at @by costs next to nothing: it
 * stands there, is carried, or is made of rubble at the bench there.  Under the
 * open sky only: two fires foul the air of a cave twice as fast as one */
static gboolean
may_light_another(
	CraftBrain *b,
	const gint *by
){
	gint cell[3];

	return !b->control->client->grid_on && !resting(b, "second fire") && !under_roof(b->control->client) && !under_ground(b->control->client) &&
	       !craft_brain_deep_down(b->control->client) &&
	       (other_furnace(b, by, cell) || craft_control_count(b->control, "furnace") > 0 ||
	        (craft_control_count(b->control, "cobblestone") >= 8 &&
	         (craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 16, TRUE, cell))));
}

/*
 * lights_another:
 *
 * The other half of what is to be smelted goes into a second furnace (0.112):
 * half an hour of an hour and a half was spent beside one, with the rubble for
 * ten more in the bag.
 *
 * Returns: whether it does something about it
 */
static gboolean
lights_another(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	JsonObject *o;
	gint cell[3];

	if (b->fire_wants == 0 || b->fire_on)
		return FALSE;
	if (resting(b, "second fire") || ++b->fire_goes > 6)
	{
		b->fire_wants = 0;
		return FALSE;
	}
	if (other_furnace(b, b->kiln, cell))
	{
		memcpy(b->fire, cell, sizeof(b->fire));
		g_free(b->fire_item);
		b->fire_item = g_strdup(b->kiln_item);
		b->fire_done = g_get_monotonic_time() + (gint64)((b->fire_piece * b->fire_wants + 6.0) * G_USEC_PER_SEC);
		o = with_string("item", b->kiln_item);
		json_object_set_int_member(o, "count", b->fire_wants);
		json_object_set_string_member(o, "do", "leave");
		json_object_set_int_member(o, "x", cell[0]);
		json_object_set_int_member(o, "y", cell[1]);
		json_object_set_int_member(o, "z", cell[2]);
		act(b, rule, "second fire", "smelt", o);
		return TRUE;
	}
	if (craft_control_count(b->control, "furnace") > 0)
	{
		sets_down(b, rule, "second fire", "furnace");
		return TRUE;
	}
	if (craft_control_count(b->control, "cobblestone") >= 8 && craft_control_count(b->control, "crafting_table") > 0 &&
	    !craft_control_nearest(b->control, "crafting_table", 16, TRUE, cell))
	{
		sets_down(b, rule, "second fire", "crafting_table");
		return TRUE;
	}
	if (craft_control_count(b->control, "cobblestone") >= 8 && craft_control_nearest(b->control, "crafting_table", 16, TRUE, cell))
	{
		o = with_string("item", "furnace");
		json_object_set_int_member(o, "count", 1);
		act(b, rule, "second fire", "craft", o);
		return TRUE;
	}
	b->fire_wants = 0;
	return FALSE;
}

/*
 * stands_in:
 *
 * One act towards something else that comes out of the furnace as the same
 * thing (0.111): glass is melted of red sand as well, and in the badlands it
 * threw that away and walked half an hour to a yellow beach.
 */
static gboolean
stands_in(
	CraftBrain            *b,
	CraftBrainRule         rule,
	const gchar           *item,
	const CraftRecipePlan *plan,
	const gchar           *raw,
	guint                  count
){
	guint i;
	guint k;

	for (i = 0; i < plan->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, i);
		GPtrArray *ways;

		if (s->entry->kind != CRAFT_RECIPE_KIND_SMELT || !goes_in(b->control->client, s->entry->inputs, raw))
			continue;
		ways = craft_recipe_index_making(b->control->client->recipe_index, s->name);
		for (k = 0; ways != NULL && k < ways->len; k++)
		{
			const CraftRecipeEntry *e = g_ptr_array_index(ways, k);
			const gchar *other = (e->kind == CRAFT_RECIPE_KIND_SMELT && e->inputs->len == 1) ? ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name : NULL;

			if (other != NULL && other[0] != '#' && strcmp(other, raw) != 0 && dig_for(b, rule, item, other, count))
				return TRUE;
		}
	}
	return FALSE;
}

static gboolean
cracks_oil(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *out
);

static gboolean
obtain(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *item,
	guint           count
);

/* ground to till: earth under the open sky with nothing on it, by water where
 * there is some */
static gboolean
ground_to_till(
	CraftBrain *b,
	gint       *cell
){
	CraftClient *c = b->control->client;
	gint lake[3];
	gdouble best = G_MAXDOUBLE;
	guint pass;

	for (pass = craft_control_nearest(b->control, "water", 24, TRUE, lake) ? 0 : 1; pass < 2 && best == G_MAXDOUBLE; pass++)
	{
		const gint reach = (pass == 0) ? 4 : 10;
		gint at[3];
		gint x;
		gint y;
		gint z;

		for (x = 0; x < 3; x++)
			at[x] = (pass == 0) ? lake[x] : (gint)floor(c->pos[x]);
		for (x = at[0] - reach; x <= at[0] + reach; x++)
			for (z = at[2] - reach; z <= at[2] + reach; z++)
				for (y = at[1] + ((pass == 0) ? 1 : 3); y >= at[1] - ((pass == 0) ? 0 : 4); y--)
				{
					const gchar *name = lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z));
					gdouble d = hypot(hypot(x + 0.5 - c->pos[0], z + 0.5 - c->pos[2]), 2.0 * (y + 1 - c->pos[1]));
					guint i;
					gboolean taken = FALSE;

					if (d >= best || d < 1.2 || name == NULL || (strcmp(name, "dirt") != 0 && !(g_str_has_suffix(name, "grass") && blocked(c, x, y, z))))
						continue;
					for (i = 1; i <= 8 && !taken; i++)
						taken = lrg_voxel_world_get_voxel(c->world, x, y + (gint)i, z) != LRG_VOXEL_AIR;
					for (i = 0; i < b->plots_n && !taken; i++)
						taken = b->plots[i][0] == x && b->plots[i][1] == y && b->plots[i][2] == z;
					if (taken)
						continue;
					best = d;
					cell[0] = x;
					cell[1] = y;
					cell[2] = z;
				}
	}
	return best < G_MAXDOUBLE;
}

/*
 * farms:
 * @e: a crop's entry
 * @want: how much of it is missing
 * @growing: (out): it is sown, and takes its time
 *
 * One act at a small field of its own (0.123): what is ripe is cut, what is
 * tilled is sown, and ground is tilled while there is seed for it.  Seed is the
 * plan's to find, like anything else.
 *
 * Returns: whether there was something to do
 */
static gboolean
farms(
	CraftBrain             *b,
	CraftBrainRule          rule,
	const CraftRecipeEntry *e,
	guint                   want,
	gboolean               *growing
){
	CraftClient *c = b->control->client;
	const guint16 crop = lrg_voxel_block_registry_lookup(c->registry, e->station);
	const guint16 tilled = lrg_voxel_block_registry_lookup(c->registry, "farmland");
	const gchar *seed = (e->inputs->len > 0) ? ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name : NULL;
	const CraftItemDef *hoe = NULL;
	JsonObject *o;
	guint alive = 0;
	gint bare = -1;
	gint cell[3];
	guint i;

	*growing = FALSE;
	if (crop == LRG_VOXEL_AIR || tilled == LRG_VOXEL_AIR || seed == NULL)
		return FALSE;
	b->sows_until = g_get_monotonic_time() + 10 * 60 * (gint64)G_USEC_PER_SEC;
	/* 1. how the field does */
	for (i = 0; i < b->plots_n; i++)
	{
		const gint *p = b->plots[i];

		/* (out of sight it is taken to grow) */
		if (!lrg_voxel_world_has_chunk(c->world, p[0] >> CRAFT_CHUNK_SHIFT, p[1] >> CRAFT_CHUNK_SHIFT, p[2] >> CRAFT_CHUNK_SHIFT))
			alive++;
		else if (lrg_voxel_world_get_voxel(c->world, p[0], p[1] + 1, p[2]) == crop)
		{
			if (lrg_voxel_world_get_state(c->world, p[0], p[1] + 1, p[2]) >= 3)
			{
				o = json_object_new();
				json_object_set_double_member(o, "x", p[0]);
				json_object_set_double_member(o, "y", p[1] + 1);
				json_object_set_double_member(o, "z", p[2]);
				json_object_set_double_member(o, "seconds", 40.0);
				act(b, rule, NULL, "dig", o);
				return TRUE;
			}
			alive++;
		}
		else if (lrg_voxel_world_get_voxel(c->world, p[0], p[1], p[2]) == tilled)
			bare = (gint)i;
		else
		{
			/* (trodden, or gone) */
			b->plots_n--;
			memmove(b->plots[i], b->plots[i + 1], (b->plots_n - i) * sizeof(b->plots[0]));
			i--;
		}
	}
	*growing = alive > 0;
	/* 2. seed into what is tilled */
	if (alive >= CLAMP(want, 1u, (guint)PLOTS) || craft_control_count(b->control, seed) == 0 || resting(b, "field"))
		return FALSE;
	if (craft_brain_deep_down(c) || under_ground(c))
	{
		climb(b, rule, NULL);
		return TRUE;
	}
	if (bare >= 0)
	{
		o = with_string("with", seed);
		json_object_set_double_member(o, "x", b->plots[bare][0]);
		json_object_set_double_member(o, "y", b->plots[bare][1]);
		json_object_set_double_member(o, "z", b->plots[bare][2]);
		act(b, rule, "field", "use", o);
		return TRUE;
	}
	/* 3. or ground for it */
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS && hoe == NULL; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->tool == CRAFT_TOOL_HOE)
			hoe = def;
	}
	if (hoe == NULL)
		return !resting(b, "make wooden_hoe") && obtain(b, rule, "wooden_hoe", 1);
	if (b->plots_n >= PLOTS || !ground_to_till(b, cell))
	{
		rest(b, "field", RESTS / 3);
		return FALSE;
	}
	memcpy(b->plots[b->plots_n++], cell, sizeof(cell));
	o = with_string("with", hoe->name);
	json_object_set_double_member(o, "x", cell[0]);
	json_object_set_double_member(o, "y", cell[1]);
	json_object_set_double_member(o, "z", cell[2]);
	act(b, rule, "field", "use", o);
	return TRUE;
}

/* whether only time is missing: nothing else of a plan is, but the seed of what
 * grows already */
static gboolean
only_waits(
	const CraftRecipePlan *plan,
	const gchar           *sown
){
	guint i;

	for (i = 0; i < plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

		if (r->need > r->have && strcmp(r->name, sown) != 0)
			return FALSE;
	}
	return TRUE;
}

/* an old car in the street, taken apart for its metal (0.134); FALSE: none about */
static gboolean
breaks_up_car(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	static const gchar *const cars[] = { "car_wreck_red", "car_wreck_blue", "car_wreck_rust", "car_wreck_taxi", "pickup_wreck_white", "pickup_wreck_green", NULL };
	const gchar *nearest = NULL;
	gdouble best = 48.0;
	JsonObject *o;
	guint i;

	if (resting(b, "old car"))
		return FALSE;
	for (i = 0; cars[i] != NULL; i++)
	{
		const gdouble *at = b->control->client->pos;
		gint cell[3];
		gdouble d;

		if (!craft_control_nearest(b->control, cars[i], 48, TRUE, cell))
			continue;
		d = hypot(cell[0] + 0.5 - at[0], cell[2] + 0.5 - at[2]);
		if (d < best)
		{
			best = d;
			nearest = cars[i];
		}
	}
	if (nearest == NULL)
		return FALSE;
	o = with_string("block", nearest);
	json_object_set_int_member(o, "count", 1);
	json_object_set_double_member(o, "seconds", 60.0);
	if (tool_for(b->control->client, nearest) != NULL)
		json_object_set_string_member(o, "with", tool_for(b->control->client, nearest)->name);
	act(b, rule, "old car", "dig", o);
	return TRUE;
}

static gboolean
obtain(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *item,
	guint           count
){
	CraftClient *c = b->control->client;
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(CraftRecipePlan) plan = NULL;
	const gchar *sown = NULL;
	guint i;

	if (c->recipe_index == NULL)
		return FALSE;
	/* no coal in sight: charcoal of a few logs, as the guide has it, where that
	 * will do (0.97: it dug tunnels for seven minutes for the first four) */
	if (strcmp(item, "coal") == 0 && b->read != NULL && strstr(b->read, "charcoal") != NULL && !resting(b, "charcoal") && !craft_brain_deep_down(c) && !under_ground(c))
	{
		gint seam[3];

		if (!craft_control_nearest(b->control, "coal_ore", 40, TRUE, seam))
		{
			if (obtain(b, rule, "charcoal", count + (guint)craft_control_count(b->control, "charcoal")))
				return TRUE;
			rest(b, "charcoal", RESTS);
		}
	}
	/* fuel: out of an old pump, when one is about and something to put it in */
	if (g_str_has_suffix(item, "_canister") && (at_the_pump(b, rule) || at_the_refinery(b, rule, item)))
		return TRUE;
	/* water: out of a lake or a river into an empty bottle */
	/* (one is enough where it is to be boiled first) */
	if (g_str_has_suffix(item, "water_bottle") && !resting(b, "fill") && craft_control_count(b->control, "empty_bottle") > 0 &&
	    (strcmp(item, "dirty_water_bottle") == 0 || craft_control_count(b->control, "dirty_water_bottle") == 0))
	{
		gint lake[3];

		if (craft_control_nearest(b->control, "water", 48, TRUE, lake))
		{
			JsonObject *o = with_string("block", "water");

			json_object_set_string_member(o, "with", "empty_bottle");
			rest(b, "fill", 5 * G_USEC_PER_SEC);
			act(b, rule, "fill", "use", o);
			return TRUE;
		}
	}
	/* a tag is any of its members: the one that is about, or can be made */
	if (item[0] == '#')
	{
		const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, item + 1);

		/* (planks of the logs one has, whatever wood they are) */
		for (i = 0; m != NULL && i < m->len; i++)
		{
			const gchar *name = g_ptr_array_index((GPtrArray *)m, i);
			GPtrArray *ways = craft_recipe_index_making(c->recipe_index, name);
			guint k;

			for (k = 0; ways != NULL && k < ways->len; k++)
			{
				const CraftRecipeEntry *e = g_ptr_array_index(ways, k);
				const CraftRecipePart *part = (e->inputs->len == 1) ? g_ptr_array_index(e->inputs, 0) : NULL;

				if (e->kind == CRAFT_RECIPE_KIND_SHAPELESS && part != NULL && part->name[0] != '#' &&
				    craft_control_count(b->control, part->name) >= (gint)part->count)
					return obtain(b, rule, name, MIN(count, 8u));
			}
		}
		for (i = 0; m != NULL && i < m->len; i++)
			if (craft_control_count(b->control, g_ptr_array_index((GPtrArray *)m, i)) > 0 &&
			    dig_for(b, rule, item, g_ptr_array_index((GPtrArray *)m, i), count))
				return TRUE;
		for (i = 0; m != NULL && i < m->len; i++)
			if (dig_for(b, rule, item, g_ptr_array_index((GPtrArray *)m, i), count))
				return TRUE;
		return m != NULL && m->len > 0 && obtain(b, rule, g_ptr_array_index((GPtrArray *)m, 0), count);
	}
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->inv[i]))
		{
			const gchar *name = craft_item_registry_get(c->items, c->inv[i].item)->name;

			g_hash_table_replace(have, (gpointer)name, GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(have, name)) + c->inv[i].count));
		}
	plan = craft_recipe_index_plan(c->recipe_index, item, count, have, NULL, NULL);
	if (plan == NULL)
		return FALSE;
	/* 1. what can be made now */
	for (i = 0; i < plan->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, i);
		JsonObject *o;
		g_autofree gchar *k = g_strdup_printf("make %s", s->name);

		if (!s->ready || resting(b, k))
			continue;
		o = with_string("item", s->name);
		if (s->entry->kind == CRAFT_RECIPE_KIND_SHAPED || s->entry->kind == CRAFT_RECIPE_KIND_SHAPELESS)
		{
			gint table[3];

			/* it takes a table: put one down, or make one first */
			if ((s->entry->width > 2 || s->entry->height > 2) &&
			    (resting(b, "shut table") ||
			     !craft_control_nearest(b->control, "crafting_table", (resting(b, "old table") || craft_brain_shut_in(c)) ? 3 : 24, TRUE, table)))
			{
				json_object_unref(o);
				/* (no room for it here a moment ago: somewhere else first) */
				if (resting(b, "place crafting_table"))
					return FALSE;
				if (craft_control_count(b->control, "crafting_table") > 0)
				{
					sets_down(b, rule, "place crafting_table", "crafting_table");
					return TRUE;
				}
				return g_strcmp0(item, "crafting_table") != 0 && obtain(b, rule, "crafting_table", 1);
			}
			json_object_set_int_member(o, "count", s->runs * MAX(1u, s->makes / MAX(1u, s->runs)));
			act(b, rule, k, "craft", o);
			return TRUE;
		}
		if (s->entry->kind == CRAFT_RECIPE_KIND_SMELT)
		{
			gint furnace[3];
			/* (steel takes three times as long as iron: it came for it too early, four
			 * times in a row, 0.112) */
			gdouble piece = (s->entry->seconds > 0.0) ? s->entry->seconds : SMELT_SECONDS;

			/* (not with every side shut: a fire uses up the air of so small a hole,
			 * and it lost thirteen of twenty beside its own furnace, 0.101) */
			if (craft_brain_shut_in(c))
			{
				json_object_unref(o);
				continue;
			}
			/* (nor where the smoke stayed just now) */
			if (resting(b, "smelt below") && (craft_brain_deep_down(c) || under_ground(c)))
			{
				json_object_unref(o);
				climb(b, rule, NULL);
				return TRUE;
			}
			if (!craft_control_nearest(b->control, "furnace", resting(b, "old furnace") ? 3 : 32, TRUE, furnace))
			{
				json_object_unref(o);
				/* (no room for it here a moment ago: somewhere else first) */
				if (resting(b, "place furnace"))
					return FALSE;
				if (craft_control_count(b->control, "furnace") > 0)
				{
					sets_down(b, rule, "place furnace", "furnace");
					return TRUE;
				}
				return g_strcmp0(item, "furnace") != 0 && obtain(b, rule, "furnace", 1);
			}
			/* (0.97) something to burn first: it stood at the furnace with eight
			 * pieces of ore and nothing to light, time and again */
			if (burns_for(b->control, s->entry->inputs) < CLAMP(s->makes, 1u, 8u) * piece && !resting(b, "firing"))
			{
				guint k2;

				/* (what is to be charcoal does not burn for it, but planks of it do;
				 * and it is not fetched for ever) */
				if (goes_in(c, s->entry->inputs, "oak_log"))
				{
					rest(b, "firing", RESTS);
					if (obtain(b, rule, "#planks", 8))
					{
						json_object_unref(o);
						return TRUE;
					}
				}
				for (k2 = 0; k2 < 2; k2++)
					if (dig_for(b, rule, "firing", (k2 == 0) ? "coal" : "#logs", (k2 == 0) ? 2 : 6))
					{
						json_object_unref(o);
						return TRUE;
					}
				rest(b, "firing", RESTS);
			}
			json_object_set_int_member(o, "count", CLAMP(s->makes, 1u, 8u));
			/* (four and more take the better part of a minute: ten minutes of an
			 * hour and a half were spent looking into the fire, 0.105) */
			if (rule == CRAFT_BRAIN_RULE_STEP && s->makes >= 4 && !c->grid_on && !resting(b, "fill the furnace"))
			{
				guint second = craft_brain_second_fire(s->makes, burns_for(b->control, s->entry->inputs), piece, may_light_another(b, furnace));
				guint first = (second > 0) ? MIN(s->makes, 16u) - second : CLAMP(s->makes, 1u, 8u);

				json_object_set_string_member(o, "do", "leave");
				if (second > 0)
				{
					json_object_set_int_member(o, "count", first);
					json_object_set_boolean_member(o, "half", TRUE);
				}
				/* (this very one: with two side by side the nearest may be the other) */
				memcpy(b->kiln, furnace, sizeof(b->kiln));
				json_object_set_int_member(o, "x", furnace[0]);
				json_object_set_int_member(o, "y", furnace[1]);
				json_object_set_int_member(o, "z", furnace[2]);
				b->fire_on = FALSE;
				b->fire_goes = 0;
				b->fire_wants = second;
				b->fire_piece = piece;
				g_free(b->kiln_item);
				b->kiln_item = g_strdup(s->name);
				b->kiln_tries = 0;
				b->kiln_back = 0;
				b->kiln_done = g_get_monotonic_time() + (gint64)((piece * first + 4.0) * G_USEC_PER_SEC);
				act(b, rule, "fill the furnace", "smelt", o);
				return TRUE;
			}
			act(b, rule, k, "smelt", o);
			return TRUE;
		}
		json_object_unref(o);
		if (s->entry->kind == CRAFT_RECIPE_KIND_MACHINE && work(b, rule, s->entry, s->runs, s->name))
			return TRUE;
	}
	/* (0.122: where one lives on what others left, metal lies in boxes.  In a town
	 * full of garages it felled trees for a pickaxe to mine iron with) */
	if (c->grid_on && rule == CRAFT_BRAIN_RULE_STEP)
	{
		gboolean metal = FALSE;
		gint box[3];

		for (i = 0; i < plan->raw->len && !metal; i++)
		{
			const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

			metal = r->need > r->have && (g_str_has_prefix(r->name, "raw_") || g_str_has_suffix(r->name, "_ore") || g_str_has_suffix(r->name, "_ingot") ||
			                              g_str_has_suffix(r->name, "_battery") || g_str_has_suffix(r->name, "_wire"));
		}
		/* (0.134) old cars in the street break up into iron and steel: it opened
		 * two hundred and forty boxes for five pieces of steel */
		for (i = 0; i < plan->raw->len && metal; i++)
		{
			const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

			if (r->need > r->have && (strcmp(r->name, "raw_iron") == 0 || strcmp(r->name, "iron_ingot") == 0 || strcmp(r->name, "steel_ingot") == 0) &&
			    breaks_up_car(b, rule))
				return TRUE;
		}
		if (metal && box_near(b, box))
		{
			loot(b, rule, box);
			return TRUE;
		}
	}
	/* (rubber and plastic come out of the plant at its own refinery, whatever the
	 * plan traces them back to: crude oil lies nowhere to be dug, 0.117) */
	for (i = 0; i < plan->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, i);

		if (s->entry->kind == CRAFT_RECIPE_KIND_CHEMISTRY && (strcmp(s->name, "rubber") == 0 || strcmp(s->name, "plastic") == 0) && cracks_oil(b, rule, s->name))
			return TRUE;
	}
	/* (and so does a canister of lubricant that is only part of it: for an hour
	 * and a half it went to its refinery and away again, with everything else an
	 * engine takes in its bag, 0.122) */
	for (i = 0; i < plan->steps->len && !c->grid_on; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(plan->steps, i);

		if (strcmp(s->name, item) != 0 && g_str_has_suffix(s->name, "_canister") && at_the_refinery(b, rule, s->name))
			return TRUE;
	}
	for (i = 0; i < plan->raw->len && !c->grid_on; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

		if (r->need > r->have && strcmp(r->name, item) != 0 && g_str_has_suffix(r->name, "_canister") && at_the_refinery(b, rule, r->name))
			return TRUE;
	}
	/* (0.123) what has to be grown: a field of its own, and everything else while
	 * that takes its time.  It picked the seeds, over and over, and waited for
	 * wheat to come out of them */
	for (i = 0; i < plan->raw->len && sown == NULL && !c->grid_on; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);
		GPtrArray *ways = (r->need > r->have) ? craft_recipe_index_making(c->recipe_index, r->name) : NULL;
		guint k;

		for (k = 0; ways != NULL && k < ways->len && sown == NULL; k++)
		{
			const CraftRecipeEntry *e = g_ptr_array_index(ways, k);
			const gchar *seed = (e->kind == CRAFT_RECIPE_KIND_GROW && e->inputs->len > 0) ? ((CraftRecipePart *)g_ptr_array_index(e->inputs, 0))->name : NULL;
			gboolean growing;

			if (seed == NULL || strcmp(seed, r->name) == 0)
				continue;
			if (farms(b, rule, e, r->need - r->have, &growing))
				return TRUE;
			if (growing)
				sown = r->name;
			else if (craft_control_count(b->control, seed) == 0 && dig_for(b, rule, item, seed, 8))
				return TRUE;
		}
	}
	if (sown != NULL && only_waits(plan, sown))
	{
		/* (beside it: nothing grows where nobody is) */
		if (!walks_to(b, rule, b->plots[0][0] + 0.5, b->plots[0][2] + 0.5, 12.0))
			waits(b, rule);
		return TRUE;
	}
	/* 2. what is missing for that */
	for (i = 0; i < plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

		if (r->need <= r->have || g_strcmp0(r->name, sown) == 0)
			continue;
		/* (wood it carries, of whatever tree, before another tree: with two logs of
		 * birch in the bag it wanted oak for the bench, and starved, 0.99) */
		if (!g_str_has_suffix(r->name, "_log") && dig_for(b, rule, item, r->name, r->need - r->have))
			return TRUE;
		if (stands_in(b, rule, item, plan, r->name, r->need - r->have))
			return TRUE;
		if (g_str_has_suffix(r->name, "_log"))
		{
			const GPtrArray *m = craft_recipe_index_tag_members(c->recipe_index, "logs");
			gint held = 0;
			guint k;

			for (k = 0; m != NULL && k < m->len; k++)
				held += craft_control_count(b->control, g_ptr_array_index((GPtrArray *)m, k));
			/* (those it has already count, whatever the plan calls them) */
			if (held >= (gint)r->need && obtain(b, rule, "#planks", 4))
				return TRUE;
			/* no oak about: any tree will do, the recipes take every wood */
			if (dig_for(b, rule, item, r->name, r->need - r->have) ||
			    (held < (gint)r->need && dig_for(b, rule, item, "#logs", r->need - (guint)held)))
				return TRUE;
		}
	}
	/* 3. the thing itself may lie about */
	if (dig_for(b, rule, item, item, count))
		return TRUE;
	/* (what lava and water make of each other lies nowhere until they do) */
	for (i = 0; i < plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

		if (r->need > r->have && quench(b, rule, r->name))
			return TRUE;
	}
	/* 4. what lies on the ground somewhere is not mined for, not even what else
	 * it can be made of: both dug for the shale under a seep of oil, for three
	 * quarters of an hour (0.99).  Where it is, the guide's marker may know */
	if (lies_open(c, item) && !c->grid_on && !g_str_has_suffix(item, "_log"))
	{
		if (to_the_seep(b, rule, item))
			return TRUE;
		if (!resting(b, "up to look") && (craft_brain_deep_down(c) || under_ground(c)))
		{
			rest(b, "up to look", RESTS);
			climb(b, rule, "surface");
			return TRUE;
		}
		return FALSE;
	}
	/* 5. or deeper than one sees from here */
	for (i = 0; i < plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(plan->raw, i);

		if (r->need <= r->have || g_strcmp0(r->name, sown) == 0)
			continue;
		if (mine_towards(b, rule, r->name))
			return TRUE;
		/* (no tree grows in a mine: up for it) */
		if (g_str_has_suffix(r->name, "_log") && !resting(b, "up for wood") && (craft_brain_deep_down(c) || under_ground(c)))
		{
			rest(b, "up for wood", RESTS);
			climb(b, rule, "surface");
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * sets_one_of:
 *
 * A step that wants something set down and names several things, any of which
 * will do: the one it carries, or else the one it can make soonest.
 *
 * Returns: whether it does something about it
 */
static gboolean
sets_one_of(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	g_auto(GStrv) all = all_names(c);
	g_autoptr(GPtrArray) said = NULL;
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	const gchar *name;
	guint i;

	if (b->read == NULL || c->recipe_index == NULL)
		return FALSE;
	said = craft_brain_named_in(b->read, (const gchar * const *)all, MOST_NAMES);
	for (i = said->len; i > 0; i--)
	{
		name = g_ptr_array_index(said, i - 1);
		if (name[0] == '#' || lrg_voxel_block_registry_lookup(c->registry, name) == LRG_VOXEL_AIR || g_hash_table_contains(b->wrong, name))
			g_ptr_array_remove_index(said, i - 1);
	}
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->inv[i]))
		{
			name = craft_item_registry_get(c->items, c->inv[i].item)->name;
			g_hash_table_replace(have, (gpointer)name, GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(have, name)) + c->inv[i].count));
		}
	for (i = 0; i < said->len; i++)
	{
		name = g_ptr_array_index(said, i);
		if (g_hash_table_lookup(have, name) == NULL)
			continue;
		/* (set down three times and the step still waits: not that one) */
		if (++b->uses > 3)
		{
			g_hash_table_add(b->wrong, g_strdup(name));
			g_free(b->wrong_for);
			b->wrong_for = g_strdup(b->read);
			b->uses = 0;
			continue;
		}
		act(b, rule, "step", "place", with_string("with", name));
		return TRUE;
	}
	name = craft_brain_easiest(c->recipe_index, said, have);
	return name != NULL && obtain(b, rule, name, 1);
}

/* ── the guide ───────────────────────────────────────────────────────── */

static void
read_free(
	gpointer data
){
	Read *r = data;

	g_free(r->target);
	g_free(r);
}

/* every name a step might speak of: tags first, they are what a guide says */
static GStrv
all_names(
	CraftClient *c
){
	static const gchar *const tags[] = { "#logs", "#planks", NULL };
	GPtrArray *a = g_ptr_array_new();
	guint i;

	for (i = 0; tags[i] != NULL; i++)
		g_ptr_array_add(a, g_strdup(tags[i]));
	for (i = 1; i < craft_item_registry_get_count(c->items); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(c->items, (guint16)i);

		if (def != NULL)
			g_ptr_array_add(a, g_strdup(def->name));
	}
	g_ptr_array_add(a, NULL);
	return (GStrv)g_ptr_array_free(a, FALSE);
}

/* what the title names outright, of what was found in the whole of it */
static const gchar *
outright(
	const gchar *title,
	const gchar *text,
	GPtrArray   *names
){
	g_autoptr(GPtrArray) all = g_ptr_array_new();
	guint i;

	for (i = 0; i < names->len; i++)
		g_ptr_array_add(all, g_ptr_array_index(names, i));
	g_ptr_array_add(all, NULL);
	return craft_brain_meant(title, text, (const gchar * const *)all->pdata);
}

/* a step is understood: keep it, and use it if it is still the one shown */
static void
understood(
	CraftBrain     *b,
	const gchar    *text,
	CraftBrainStep  step,
	const gchar    *target,
	const gchar    *by
){
	Read *r = g_new0(Read, 1);

	r->step = step;
	r->target = g_strdup(target);
	g_hash_table_replace(b->known, g_strdup(text), r);
	g_free(b->read);
	b->read = g_strdup(text);
	note(b, "the guide's step means %s %s (%s)", step_label(step), target != NULL ? target : "", by);
}

/* "0/8": how many are still missing */
static guint
missing(
	const gchar *progress
){
	const gchar *slash = (progress != NULL) ? strchr(progress, '/') : NULL;
	gint64 had = (slash != NULL) ? g_ascii_strtoll(progress, NULL, 10) : 0;
	gint64 of = (slash != NULL) ? g_ascii_strtoll(slash + 1, NULL, 10) : 1;

	return (guint)CLAMP(of - had, 1, 64);
}

/* "2/8": how many it is about in all */
static guint
whole(
	const gchar *progress
){
	const gchar *slash = (progress != NULL) ? strchr(progress, '/') : NULL;

	return (guint)CLAMP((slash != NULL) ? g_ascii_strtoll(slash + 1, NULL, 10) : 1, 1, 64);
}

typedef struct
{
	CraftBrain *brain;
	gchar      *text;
	gchar      *title;
	GPtrArray  *names;
} Asked;

static void
on_judged(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Asked *a = data;
	CraftJudge *judge = CRAFT_JUDGE(source);
	g_autoptr(GError) error = NULL;
	gboolean ok = craft_judge_ask_finish(judge, result, &error);

	/* (cancelled: the brain is gone) */
	if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		CraftBrain *b = a->brain;
		const gchar *kind = ok ? craft_judge_get_choice(judge, "kind") : NULL;
		const gchar *target = ok ? craft_judge_get_choice(judge, "thing") : NULL;
		const gchar *plain = outright(a->title, a->text, a->names);
		CraftBrainStep step = CRAFT_BRAIN_STEP_NONE;
		guint i;

		b->asking = FALSE;
		for (i = 0; kind != NULL && i < G_N_ELEMENTS(steps); i++)
			if (g_strcmp0(steps[i].label, kind) == 0)
				step = steps[i].step;
		if (step == CRAFT_BRAIN_STEP_NONE)
		{
			/* no answer is no answer: the words decide, and the journal says so */
			note(b, "no judgment (%s): by its words", (error != NULL) ? error->message : "nothing chosen");
			understood(b, a->text, craft_brain_read_step(a->title, a->text), (plain != NULL) ? plain : a->names->len > 0 ? g_ptr_array_index(a->names, 0) : NULL, "words");
		}
		else
		{
			/* (to get or make something is to get or make some thing: the likeliest
			 * of those its text speaks of, even as an example) */
			if (craft_judge_get_probability(judge, "named") < 0.5 && step != CRAFT_BRAIN_STEP_GATHER && step != CRAFT_BRAIN_STEP_CRAFT)
				target = NULL;
			/* (one thing in the title, and no judging about it) */
			if (plain != NULL)
				target = plain;
			/* (what its title says outright is named: "Set up a workstation") */
			if (target == NULL)
			{
				g_autofree gchar *title = plain_words(a->title);

				for (i = 0; i < a->names->len && target == NULL; i++)
				{
					g_autofree gchar *name = plain_words(g_ptr_array_index(a->names, i));

					if (strstr(title, name) != NULL)
						target = g_ptr_array_index(a->names, i);
				}
			}
			understood(b, a->text, step, target, "judged");
		}
	}
	g_ptr_array_unref(a->names);
	g_free(a->text);
	g_free(a->title);
	g_free(a);
}

/* @text with things called as the files call them: "wall cabinet" is a
 * rack_wall, and a gun rack was made for it (0.97) */
static gchar *
by_file(
	const gchar         *text,
	const gchar * const *names
){
	gchar *out = g_strdup(text);
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *label = craft_recipe_humanize(names[i]);
		g_autofree gchar *said = plain_words(label);
		g_autofree gchar *filed = plain_words(names[i]);
		g_autofree gchar *quoted = NULL;
		g_autofree gchar *pattern = NULL;
		g_autoptr(GRegex) regex = NULL;
		gchar *next;

		if (names[i][0] == '#' || strcmp(said, filed) == 0)
			continue;
		quoted = g_regex_escape_string(label, -1);
		pattern = g_strdup_printf("\\b%s", quoted);
		regex = g_regex_new(pattern, G_REGEX_CASELESS, 0, NULL);
		next = (regex != NULL) ? g_regex_replace_literal(regex, out, -1, 0, names[i], 0, NULL) : NULL;
		if (next != NULL)
		{
			g_free(out);
			out = next;
		}
	}
	return out;
}

/* finds out what the step asks for: from the model, or from its words */
static void
think(
	CraftBrain  *b,
	const gchar *title,
	const gchar *text
){
	CraftClient *c = b->control->client;
	g_autofree gchar *written = g_strdup_printf("%s. %s", title, text);
	g_auto(GStrv) names = all_names(c);
	/* (what the files call by another name than people do) */
	g_autofree gchar *both = by_file(written, (const gchar * const *)names);
	GPtrArray *said = craft_brain_named_in(both, (const gchar * const *)names, MOST_NAMES);

	/* "make a pickaxe" names none of them: all that end so may be meant */
	{
		g_autofree gchar *words = plain_words(title);
		g_auto(GStrv) each = g_strsplit(words, " ", -1);
		guint w;
		guint i;

		for (w = 0; each[w] != NULL; w++)
		{
			g_autofree gchar *end = g_strdup_printf("_%s", each[w]);

			for (i = 0; strlen(each[w]) > 3 && names[i] != NULL && said->len < MOST_NAMES; i++)
				if (g_str_has_suffix(names[i], end) && !g_ptr_array_find_with_equal_func(said, names[i], g_str_equal, NULL))
					g_ptr_array_add(said, g_strdup(names[i]));
		}
	}
	/* (what it was taken for, and was not) */
	if (g_strcmp0(b->wrong_for, written) == 0)
	{
		guint i;

		for (i = said->len; i > 0; i--)
			if (g_hash_table_contains(b->wrong, g_ptr_array_index(said, i - 1)))
				g_ptr_array_remove_index(said, i - 1);
	}
	/* "Smelt iron" says outright what it wants: its text speaks of the furnace,
	 * and that was built and set down for forty minutes */
	if (g_str_has_prefix(title, "Smelt ") && strchr(title + 6, ' ') == NULL)
	{
		g_autofree gchar *ingot = g_strdup_printf("%s_ingot", title + 6);

		if (craft_item_registry_lookup(c->items, ingot) != 0)
		{
			understood(b, text, CRAFT_BRAIN_STEP_CRAFT, ingot, "its title");
			g_ptr_array_unref(said);
			return;
		}
	}
	/* as does "Build something to drive": its text speaks of parts, and a
	 * player with a motorcycle in the bag made circuit boards (0.121) */
	if (g_str_has_suffix(title, " to drive") || g_str_has_prefix(title, "Drive "))
	{
		understood(b, text, CRAFT_BRAIN_STEP_DRIVE, NULL, "its title");
		g_ptr_array_unref(said);
		return;
	}
	/* and what the step before was about ("place it") */
	if (b->target != NULL && !(g_strcmp0(b->wrong_for, written) == 0 && g_hash_table_contains(b->wrong, b->target)) && said->len < MOST_NAMES && !g_ptr_array_find_with_equal_func(said, b->target, g_str_equal, NULL))
		g_ptr_array_add(said, g_strdup(b->target));

	if (b->judge != NULL)
	{
		g_autoptr(GPtrArray) labels = g_ptr_array_new();
		g_autoptr(GPtrArray) means = g_ptr_array_new();
		g_autoptr(GError) error = NULL;
		guint i;
		gboolean ok;
		Asked *a;

		for (i = 0; i < G_N_ELEMENTS(steps); i++)
		{
			g_ptr_array_add(labels, (gpointer)steps[i].label);
			g_ptr_array_add(means, (gpointer)steps[i].means);
		}
		g_ptr_array_add(labels, NULL);
		g_ptr_array_add(means, NULL);
		/* (only the game's own words go out: nothing of the player or the world) */
		if (b->read != NULL)
		{
			g_autofree gchar *state = g_strdup_printf("The step before, which is done: %s\nThis step: %s", b->read, written);

			craft_judge_begin(b->judge, state);
		}
		else
			craft_judge_begin(b->judge, written);
		ok = craft_judge_add_choice(b->judge, "kind", "What does this step of a game's guide ask the player to do to complete it?",
		                            (const gchar * const *)labels->pdata, (const gchar * const *)means->pdata, &error);
		if (ok && said->len > 0)
		{
			g_autoptr(GPtrArray) things = g_ptr_array_new();
			g_autoptr(GPtrArray) called = g_ptr_array_new_with_free_func(g_free);

			for (i = 0; i < said->len; i++)
			{
				g_ptr_array_add(things, g_ptr_array_index(said, i));
				g_ptr_array_add(called, craft_recipe_humanize(g_ptr_array_index(said, i)));
			}
			g_ptr_array_add(things, NULL);
			g_ptr_array_add(called, NULL);
			ok = craft_judge_add_choice(b->judge, "thing", "Which of these things does the player have to end up with, set down, use or consume to complete the step?",
			                            (const gchar * const *)things->pdata, (const gchar * const *)called->pdata, &error) &&
			     craft_judge_add_noul(b->judge, "named", "Is the thing that completes the step named in its text?",
			                          "The text names the very item or block that the player has to get, make, place, use or consume.",
			                          "The text only describes what to do or where to go, and the items it mentions are examples or hints.", &error);
		}
		if (ok)
		{
			a = g_new0(Asked, 1);
			a->brain = b;
			a->text = g_strdup(text);
			a->title = g_strdup(title);
			a->names = said;
			b->asking = TRUE;
			craft_judge_ask_async(b->judge, b->cancellable, on_judged, a);
			return;
		}
		note(b, "the step cannot be asked about: %s", error != NULL ? error->message : "?");
	}
	{
		const gchar *plain = outright(title, text, said);

		understood(b, text, craft_brain_read_step(title, text), (plain != NULL) ? plain : (said->len > 0) ? g_ptr_array_index(said, 0) : NULL, "words");
	}
	g_ptr_array_unref(said);
}

/* ── what comes next ─────────────────────────────────────────────────── */

/* what lies in the ground or grows on it: not the glass of somebody's window */
static gboolean
of_the_ground(
	const gchar *item
){
	static const gchar *const things[] = { "stone", "cobblestone", "sand", "gravel", "clay", "dirt", "coal", "flint", "granite", "limestone", "ice", NULL };

	return g_strv_contains(things, item) || g_str_has_suffix(item, "_log") || g_str_has_suffix(item, "_ore") || g_str_has_prefix(item, "raw_");
}

/* the nearest container not searched yet */
static gboolean
box_near(
	CraftBrain *b,
	gint       *cell
){
	CraftClient *c = b->control->client;
	gdouble best = G_MAXDOUBLE;
	const gchar *words = NULL;
	g_autofree gchar *low = NULL;
	guint i;

	/* the boxes the guide speaks of are worth a longer way ("look in the trunks of wrecked cars") */
	if (c->guide != NULL)
		g_variant_get_child(c->guide, 2, "&s", &words);
	low = g_ascii_strdown(words != NULL ? words : "", -1);
	for (i = 0; boxes[i] != NULL; i++)
	{
		const gchar *last = strrchr(boxes[i], '_');
		gboolean named = strstr(low, (last != NULL) ? last + 1 : boxes[i]) != NULL;
		JsonArray *a;
		guint k;

		for (k = 0; k < G_N_ELEMENTS(places) && !named; k++)
			named = strcmp(places[k].box, boxes[i]) == 0 && strstr(low, places[k].word) != NULL;
		/* (and one sees a car from further off than a cupboard) */
		a = craft_control_find(b->control, boxes[i], named ? 64 : 40, named ? 24 : 6);

		for (k = 0; k < json_array_get_length(a); k++)
		{
			JsonObject *found = json_array_get_object_element(a, k);
			JsonArray *at = json_object_has_member(found, "cell") ? json_object_get_array_member(found, "cell") : NULL;

			/* (one aboard a camper or a car has no cell of the world) */
			if (at == NULL)
				continue;
			{
				gint p[3] = { (gint)json_array_get_double_element(at, 0), (gint)json_array_get_double_element(at, 1), (gint)json_array_get_double_element(at, 2) };
				g_autofree gchar *key = g_strdup_printf("%d %d %d", p[0], p[1], p[2]);
				gdouble d = hypot(hypot(p[0] - c->pos[0], p[2] - c->pos[2]), 3.0 * (p[1] - c->pos[1])) * (named ? 0.2 : 1.0);

				if (d < best && !g_hash_table_contains(b->searched, key))
				{
					best = d;
					memcpy(cell, p, sizeof(p));
				}
			}
		}
		json_array_unref(a);
	}
	return best < G_MAXDOUBLE;
}

static void
loot(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *cell
){
	JsonObject *o = json_object_new();

	json_object_set_double_member(o, "x", cell[0]);
	json_object_set_double_member(o, "y", cell[1]);
	json_object_set_double_member(o, "z", cell[2]);
	g_hash_table_add(b->searched, g_strdup_printf("%d %d %d", cell[0], cell[1], cell[2]));
	b->looting = TRUE;
	act(b, rule, NULL, "use", o);
	b->box_tried = b->call != NULL;
	memcpy(b->box, cell, sizeof(b->box));
}

/* whether there is water where a wander in that direction leads */
static gboolean
at_sea(
	CraftClient *c,
	gdouble      degrees
){
	gdouble a = degrees * G_PI / 180.0;
	gint x = (gint)floor(c->pos[0] - sin(a) * FAR_ENOUGH);
	gint z = (gint)floor(c->pos[2] - cos(a) * FAR_ENOUGH);
	gint y;

	for (y = MIN((gint)c->pos[1] + 40, c->max_y); y > (gint)c->pos[1] - 40 && y > c->min_y; y--)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);

		if (id != LRG_VOXEL_AIR)
			return lrg_voxel_block_registry_is_fluid(c->registry, id);
	}
	return FALSE;
}

/* whether what is over the head is the ground, not a roof */
static gboolean
under_ground(
	CraftClient *c
){
	gint y;

	for (y = (gint)floor(c->pos[1]) + 2; y < (gint)c->pos[1] + 24 && y < c->max_y; y++)
	{
		guint16 id = lrg_voxel_world_get_voxel(c->world, (gint)floor(c->pos[0]), y, (gint)floor(c->pos[2]));

		if (lrg_voxel_block_registry_is_collidable(c->registry, id))
			return of_the_land(c, id);
	}
	return FALSE;
}

/* ── the night, and what was lost ────────────────────────────────────── */

/* legs it walks towards what it lost before it lets it be */
/* a hole is no deeper than this, and nobody sits in one longer (an ordinary
 * night takes nine minutes; where the sun stands still it would starve) */
#define HOLE_DEPTH (5)
#define NIGHT_MOST (15 * 60 * G_USEC_PER_SEC)

static gboolean
blocked(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	return lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z));
}

/* whether a cell is a hole in the rock with no way on, but for the side it was
 * dug from */
static gboolean
niche(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z,
	gint         from_x,
	gint         from_z
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	guint i;

	if (!blocked(c, x, y - 1, z) || !blocked(c, x, y + 1, z))
		return FALSE;
	for (i = 0; i < 4; i++)
		if ((x + side[i][0] != from_x || z + side[i][1] != from_z) && !blocked(c, x + side[i][0], y, z + side[i][1]))
			return FALSE;
	return TRUE;
}

/**
 * craft_brain_shut_in: (skip)
 * @c: a client in a world
 *
 * Whether nothing can walk up to the player: all four sides and the lid are
 * shut.  A niche dug for a bench is no way in (0.103): it was taken for one,
 * and before the bench stood in it the hole was dug deeper.
 *
 * Returns: %TRUE when it is walled in
 */
gboolean
craft_brain_shut_in(
	CraftClient *c
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	gint i;
	gint k;

	for (k = 0; k < 2; k++)
		for (i = 0; i < 4; i++)
			if (!blocked(c, x + side[i][0], y + k, z + side[i][1]) && !niche(c, x + side[i][0], y + k, z + side[i][1], x, z))
				return FALSE;
	return blocked(c, x, y + 2, z);
}

/**
 * craft_brain_sound_ground: (skip)
 * @c: a client in a world
 * @x: a cell to stand in
 * @y: a cell to stand in
 * @z: a cell to stand in
 *
 * Whether a hole three deep can be dug here for the night: natural ground
 * under it with rock or earth all round, neither water nor a cave below or
 * beside, room to stand and no roof but leaves.
 *
 * Returns: %TRUE when it can
 */
gboolean
craft_brain_sound_ground(
	CraftClient *c,
	gint         x,
	gint         y,
	gint         z
){
	gint k;

	if (blocked(c, x, y, z) || blocked(c, x, y + 1, z) || !blocked(c, x, y - 4, z) ||
	    lrg_voxel_block_registry_is_fluid(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z)))
		return FALSE;
	/* (nobody's floor or terrace, and no house: what stands under a roof is not
	 * out in the night, and it went in and out all evening) */
	if (!of_the_land(c, lrg_voxel_world_get_voxel(c->world, x, y - 1, z)))
		return FALSE;
	for (k = y + 2; k < y + 9; k++)
		if (blocked(c, x, k, z) && strstr(lrg_voxel_block_registry_get_name(c->registry, lrg_voxel_world_get_voxel(c->world, x, k, z)), "leaves") == NULL)
			return FALSE;
	for (k = 1; k <= 3; k++)
		if (!blocked(c, x, y - k, z) || !blocked(c, x + 1, y - k, z) || !blocked(c, x - 1, y - k, z) || !blocked(c, x, y - k, z + 1) || !blocked(c, x, y - k, z - 1))
			return FALSE;
	return TRUE;
}

/* the nearest such place within a few steps, so that the first block is not
 * dug to find out (0.98) */
static gboolean
sound_near(
	CraftClient *c,
	gint         cell[3]
){
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	gint best = G_MAXINT;
	gint dx;
	gint dy;
	gint dz;

	for (dx = -12; dx <= 12; dx++)
		for (dz = -12; dz <= 12; dz++)
			for (dy = -3; dy <= 3; dy++)
			{
				gint d = dx * dx + dz * dz + 4 * dy * dy;

				if (d >= best || !craft_brain_sound_ground(c, x + dx, y + dy, z + dz))
					continue;
				best = d;
				cell[0] = x + dx;
				cell[1] = y + dy;
				cell[2] = z + dz;
			}
	return best != G_MAXINT;
}

/*
 * dig_in:
 *
 * One act towards a night out of reach (0.97): three blocks straight down, a
 * block over the head, and waiting.  It goes by what stands round it now, not
 * by what it did before, so whatever breaks it open is mended.
 *
 * Returns: whether there was something to do; %FALSE where nobody can dig in
 */
static gboolean
dig_in(
	CraftBrain *b
){
	/* (what falls comes last: it stays up only until the block beside it goes) */
	static const gchar *const lids[] = { "cobblestone", "dirt", "stone", "granite", "sandstone", "marble", "basalt", "deepslate", "white_terracotta",
	                                     "oak_planks", "birch_planks", "spruce_planks", "clay", "snow", "sand", "red_sand", "gravel", NULL };
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	CraftClient *c = b->control->client;
	gint x = (gint)floor(c->pos[0]);
	gint y = (gint)floor(c->pos[1] + 0.05);
	gint z = (gint)floor(c->pos[2]);
	JsonObject *o;
	gboolean walls = TRUE;
	gboolean rim = FALSE;
	gboolean rock = TRUE;
	g_autofree gchar *fall = g_strdup_printf("fall %d", y);
	gint cell[3];
	guint i;

	for (i = 0; i < 4; i++)
	{
		walls &= blocked(c, x + side[i][0], y, z + side[i][1]) && blocked(c, x + side[i][0], y + 1, z + side[i][1]);
		rim |= blocked(c, x + side[i][0], y + 2, z + side[i][1]);
		/* (beside the block that goes: water and lava came in, or a cave) */
		rock &= blocked(c, x + side[i][0], y - 1, z + side[i][1]);
	}
	if (b->hole == G_MININT || y > b->hole)
		b->hole = y;
	/* (the block has just gone: it is about to drop into the hole.  Once for
	 * each level) */
	if (!blocked(c, x, y - 1, z) && blocked(c, x, y - 2, z) && fabs(c->pos[0] - (x + 0.5)) <= 0.19 && fabs(c->pos[2] - (z + 0.5)) <= 0.19 && !resting(b, fall))
	{
		rest(b, fall, 2 * G_USEC_PER_SEC);
		b->next = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
		return TRUE;
	}
	o = json_object_new();
	if (craft_brain_shut_in(c))
	{
		b->hid = TRUE;
		if (b->night_since == 0)
			b->night_since = g_get_monotonic_time();
		json_object_set_double_member(o, "seconds", 10.0);
		act(b, CRAFT_BRAIN_RULE_NIGHT, NULL, "wait", o);
		return TRUE;
	}
	/* (first a place where that will do.  In a hole begun already it is seen
	 * as it goes) */
	if (!walls && blocked(c, x, y - 1, z) && b->hole - y < 1 && !craft_brain_sound_ground(c, x, y, z) && !resting(b, "sound") && sound_near(c, cell))
	{
		rest(b, "sound", 20 * G_USEC_PER_SEC);
		b->hole = G_MININT;
		json_object_set_double_member(o, "x", cell[0]);
		json_object_set_double_member(o, "y", cell[1]);
		json_object_set_double_member(o, "z", cell[2]);
		json_object_set_double_member(o, "within", 0.1);
		json_object_set_double_member(o, "seconds", 15.0);
		act(b, CRAFT_BRAIN_RULE_NIGHT, NULL, "walk", o);
		return TRUE;
	}
	/* (in the middle of the block, or it stays up on the rim of the next one
	 * when this one is gone: it dug one block, stood there, and went looking for
	 * another place half the night, 0.98) */
	if (!walls && !resting(b, "middle") && (fabs(c->pos[0] - (x + 0.5)) > 0.12 || fabs(c->pos[2] - (z + 0.5)) > 0.12))
	{
		gboolean gone = !blocked(c, x, y - 1, z);

		rest(b, "middle", 3 * G_USEC_PER_SEC);
		json_object_set_double_member(o, "x", x);
		json_object_set_double_member(o, "y", gone ? y - 1 : y);
		json_object_set_double_member(o, "z", z);
		json_object_set_double_member(o, "within", 0.1);
		json_object_set_double_member(o, "seconds", 4.0);
		act(b, CRAFT_BRAIN_RULE_NIGHT, NULL, "walk", o);
		return TRUE;
	}
	json_object_set_double_member(o, "x", x);
	json_object_set_double_member(o, "z", z);
	if (walls && rim)
	{
		for (i = 0; lids[i] != NULL; i++)
			if (craft_control_count(b->control, lids[i]) > 0)
			{
				b->hid = TRUE;
				json_object_set_double_member(o, "y", y + 2);
				json_object_set_string_member(o, "with", lids[i]);
				act(b, CRAFT_BRAIN_RULE_NIGHT, "night", "place", o);
				return TRUE;
			}
	}
	/* (not into a cave, nor into water) */
	else if (rock && !lrg_voxel_block_registry_is_fluid(c->registry, lrg_voxel_world_get_voxel(c->world, x, y, z)) && blocked(c, x, y - 1, z) && blocked(c, x, y - 2, z) && b->hole - y < HOLE_DEPTH)
	{
		json_object_set_double_member(o, "y", y - 1);
		json_object_set_double_member(o, "seconds", 25.0);
		act(b, CRAFT_BRAIN_RULE_NIGHT, "night", "dig", o);
		return TRUE;
	}
	json_object_unref(o);
	return FALSE;
}

/**
 * craft_brain_deep_down: (skip)
 * @c: a client in a world
 *
 * Whether the player is far under the surface: day and night are one there,
 * and a mine is worked on through both.  Twelve blocks of rock overhead, and
 * trees are none.
 *
 * Returns: %TRUE when it is
 */
gboolean
craft_brain_deep_down(
	CraftClient *c
){
	gint x = (gint)floor(c->pos[0]);
	gint z = (gint)floor(c->pos[2]);
	gint y;
	guint rock = 0;

	/* (a tall tree is no rock: under its crown a hole of three passed for a mine) */
	for (y = (gint)floor(c->pos[1]) + 2; y < c->max_y && rock < 12; y++)
		rock += (blocked(c, x, y, z) && !of_a_tree(c, x, y, z)) ? 1 : 0;
	return rock >= 12;
}

/* whether the night is no matter where it is: some rock overhead will do (0.101).
 * Eleven blocks down in its own stair it went and dug a hole for the night */
static gboolean
under_way(
	CraftClient *c
){
	gint y = (gint)floor(c->pos[1]);
	guint rock = 0;
	gint k;

	if (craft_brain_deep_down(c))
		return TRUE;
	for (k = 2; k < 12; k++)
		rock += blocked(c, (gint)floor(c->pos[0]), y + k, (gint)floor(c->pos[2])) ? 1 : 0;
	return rock >= 5 && under_ground(c);
}

/* whether the bag makes another stone pickaxe where it stands */
static gboolean
spare_pickaxe(
	CraftBrain *b
){
	return stone_carried(b) >= 3 &&
	       (wood_carried(b) >= 6 || (craft_control_count(b->control, "stick") >= 2 && craft_control_count(b->control, "crafting_table") > 0));
}

/* whether a roof that is not the ground is over it: a house, a tent, a base */
static gboolean
under_roof(
	CraftClient *c
){
	gint x = (gint)floor(c->pos[0]);
	gint z = (gint)floor(c->pos[2]);
	gint y;

	for (y = (gint)floor(c->pos[1]) + 2; y < (gint)c->pos[1] + 9; y++)
		if (blocked(c, x, y, z))
		{
			guint16 id = lrg_voxel_world_get_voxel(c->world, x, y, z);
			const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);

			/* (nor is an overhang of snow or rock, or a branch, 0.101) */
			return !under_ground(c) && !of_the_land(c, id) && strstr(name, "leaves") == NULL && !g_str_has_suffix(name, "_log");
		}
	return FALSE;
}

/* the nearest thing it lost in the world it is in, where it died last before
 * all else (0.122: what it had for its hideout lay there, and it went for an
 * empty body behind a wall, six times); FALSE when there is none */
static gboolean
lost_at(
	CraftBrain *b,
	gdouble     at[3]
){
	CraftClient *c = b->control->client;
	gdouble best = G_MAXDOUBLE;
	guint i;

	for (i = 0; c->body_marks != NULL && i + 2 < c->body_marks->len; i += 3)
	{
		const gdouble *p = &g_array_index(c->body_marks, gdouble, i);
		gdouble d = hypot(p[0] - c->pos[0], p[2] - c->pos[2]);
		g_autofree gchar *key = g_strdup_printf("mark %.0f %.0f", floor(p[0]), floor(p[2]));

		if (d >= 600.0 || craft_dimension_at(p[0], p[2]) != craft_dimension_at(c->pos[0], c->pos[2]) || resting(b, key))
			continue;
		if (b->died_at != 0 && hypot(p[0] - b->died[0], p[2] - b->died[1]) < 4.0)
			d -= 1000.0;
		if (d >= best)
			continue;
		best = d;
		memcpy(at, p, sizeof(gdouble) * 3);
	}
	if (best < 600.0)
	{
		b->fetching[0] = at[0];
		b->fetching[1] = at[2];
	}
	return best < 600.0;
}

/*
 * piece_near:
 *
 * What it lost lies scattered round the mark, and only what is within two
 * blocks comes to it (0.108): the nearest piece it has not gone to yet.
 *
 * Returns: its number, 0 for none
 */
static guint
piece_near(
	CraftBrain    *b,
	const gdouble  lost[3]
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	gdouble best = 8.0;
	guint found = 0;

	if (hypot(lost[0] - c->pos[0], lost[2] - c->pos[2]) > 8.0 || ABS(lost[1] - c->pos[1]) > 6.0)
		return 0;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		g_autofree gchar *key = NULL;
		gdouble d;

		if (g_strcmp0(e->kind, "item") != 0)
			continue;
		d = hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), e->pos[1] - c->pos[1]);
		key = g_strdup_printf("piece %u", e->id);
		if (d >= best || resting(b, key))
			continue;
		best = d;
		found = e->id;
	}
	return found;
}

/* its own body, where @lost is marked; 0: none to be seen, or opened just now */
static guint
body_near(
	CraftBrain    *b,
	const gdouble  lost[3]
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;

	if (hypot(lost[0] - c->pos[0], lost[2] - c->pos[2]) > 12.0)
		return 0;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		g_autofree gchar *key = NULL;

		if (g_strcmp0(e->kind, "body") != 0 || hypot(hypot(e->pos[0] - lost[0], e->pos[2] - lost[2]), e->pos[1] - lost[1]) > 2.5)
			continue;
		key = g_strdup_printf("body %u", e->id);
		if (!resting(b, key))
			return e->id;
	}
	return 0;
}

/* ── research ────────────────────────────────────────────────────────── */

/**
 * craft_brain_study:
 * @table: the research there is
 * @done: (array): for each of its nodes, whether that is done (not 0)
 * @title: a step's title: "Research engines"
 *
 * What to put into the desk for a step.  The node its title names, by what it
 * is called as well as by its id: "engines" is vehicles, and for an hour and a
 * half flint, leather and seeds were gathered for other things, 0.120.  When
 * that one is not open yet, what has to come before it; with none named
 * ("Research something") the first that is open.
 *
 * Returns: (nullable) (transfer none): the node; %NULL: none is open
 */
const CraftResearchNode *
craft_brain_study(
	CraftResearchTable *table,
	const guint8       *done,
	const gchar        *title
){
	const CraftResearchNode *named = NULL;
	const CraftResearchNode *first = NULL;
	g_autofree gchar *low = g_ascii_strdown(title, -1);
	g_auto(GStrv) words = g_strsplit_set(low, " ,.:-", -1);
	gint best = 0;
	guint n_nodes = craft_research_table_get_count(table);
	guint i;
	guint k;

	for (i = 0; i < n_nodes; i++)
	{
		const CraftResearchNode *n = craft_research_table_get(table, i);

		if (done[i] != 0)
			continue;
		if (first == NULL && craft_research_node_available(n, done))
			first = n;
		if (strcmp(n->id, "research") == 0)
			continue;
		/* ("server rooms" is server_rooms, "living on Mars" mars_living; and the
		 * fewer words of it the title leaves out the better: "railway engines"
		 * is not "engines") */
		for (k = 0; k < 2; k++)
		{
			g_autofree gchar *called = g_ascii_strdown((k == 0) ? n->id : (n->name != NULL) ? n->name : "", -1);
			g_auto(GStrv) parts = g_strsplit_set(called, " _-", -1);
			gint score = 0;
			guint j;

			for (j = 0; parts[j] != NULL; j++)
				if (*parts[j] != '\0')
					score += g_strv_contains((const gchar *const *)words, parts[j]) ? 10 : -1;
			if (score > best)
			{
				best = score;
				named = n;
			}
		}
	}
	/* down what it waits for, to one that is open (no deeper than there are nodes) */
	for (k = 0; named != NULL && !craft_research_node_available(named, done) && k < n_nodes; k++)
	{
		const CraftResearchNode *before = NULL;

		for (i = 0; named->requires != NULL && i < named->requires->len && before == NULL; i++)
		{
			guint at = g_array_index(named->requires, guint, i);

			if (at < n_nodes && done[at] == 0)
				before = craft_research_table_get(table, at);
		}
		named = before;
	}
	return (named != NULL) ? named : first;
}

static const CraftResearchNode *
to_study(
	CraftClient *c,
	const gchar *title
){
	return (c->research != NULL && c->research_done != NULL) ? craft_brain_study(c->research, c->research_done, title) : NULL;
}

/* the tag a sample of any kind is of: planks or logs */
static const gchar *
sample_tag(
	CraftClient               *c,
	const CraftResearchSample *sample
){
	return craft_research_sample_takes(sample, craft_item_registry_lookup(c->items, "oak_planks")) ? "#planks" : "#logs";
}

/* how many of a sample are carried, and one of them; its name, or its tag,
 * when there are none */
static guint
sample_held(
	CraftClient                *c,
	const CraftResearchSample  *sample,
	const gchar               **name
){
	guint n = 0;
	guint i;

	*name = (sample->any != NULL) ? sample_tag(c, sample) : craft_item_registry_get(c->items, sample->item)->name;
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
		if (!craft_item_stack_is_empty(&c->inv[i]) && craft_research_sample_takes(sample, c->inv[i].item))
		{
			n += c->inv[i].count;
			*name = craft_item_registry_get(c->items, c->inv[i].item)->name;
		}
	return n;
}

/* how many of @sample lie in the desk that is open */
static guint
sample_inside(
	CraftClient                *c,
	const CraftResearchSample  *sample
){
	guint n = 0;
	guint k;

	for (k = 0; k < c->container_size && k < 9; k++)
		if (!craft_item_stack_is_empty(&c->container[k]) && craft_research_sample_takes(sample, c->container[k].item))
			n += c->container[k].count;
	return n;
}

/**
 * craft_brain_next_sample:
 * @wants: (array length=n): how many of each sample the research takes
 * @inside: (array length=n): how many of each lie in the desk
 * @held: (array length=n): how many of each are carried
 * @n: how many samples there are
 * @from: the first that was not put in yet on this visit
 *
 * Which sample goes into the open research desk next: the first the desk still
 * lacks and the player has.
 *
 * Returns: its index, or @n when there is nothing to put in
 */
guint
craft_brain_next_sample(
	const guint *wants,
	const guint *inside,
	const guint *held,
	guint        n,
	guint        from
){
	guint i;

	for (i = from; i < n; i++)
		if (inside[i] < wants[i] && held[i] > 0)
			return i;
	return n;
}

/* something to burn, into the generator at @at; FALSE when that was just done */
static gboolean
stoke(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *at
){
	JsonObject *o;

	if (craft_control_count(b->control, "coal") == 0)
	{
		b->lacks = "coal";
		return dig_for(b, rule, "firing", "coal", 4) || mine_towards(b, rule, "coal");
	}
	b->lacks = NULL;
	if (resting(b, "stoke"))
		return FALSE;
	/* (with wire in hand one lays it, and no window opens) */
	o = with_string("with", "coal");
	json_object_set_double_member(o, "x", at[0]);
	json_object_set_double_member(o, "y", at[1]);
	json_object_set_double_member(o, "z", at[2]);
	act(b, rule, "stoke", "use", o);
	return TRUE;
}

/*
 * along_the_wire:
 *
 * Follows the wire from a machine at @at, cell by cell, to a generator.
 *
 * Returns: whether it leads to one; @out is where
 */
static gboolean
along_the_wire(
	CraftClient *c,
	const gint  *at,
	guint16      wire,
	guint16      engine,
	gint        *out
){
	static const gint next[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	gint seen[96][3];
	guint n = 1;
	guint i;
	guint k;
	guint m;

	memcpy(seen[0], at, sizeof(seen[0]));
	for (i = 0; i < n; i++)
		for (k = 0; k < 6; k++)
		{
			gint p[3] = { seen[i][0] + next[k][0], seen[i][1] + next[k][1], seen[i][2] + next[k][2] };
			guint16 id = lrg_voxel_world_get_voxel(c->world, p[0], p[1], p[2]);

			/* (not one that only stands beside the machine) */
			if (id == engine && i > 0)
			{
				memcpy(out, p, sizeof(p));
				return TRUE;
			}
			if (id != wire || n >= G_N_ELEMENTS(seen))
				continue;
			for (m = 0; m < n && memcmp(seen[m], p, sizeof(p)) != 0; m++)
				;
			if (m == n)
				memcpy(seen[n++], p, sizeof(p));
		}
	return FALSE;
}

/*
 * wire_up:
 *
 * One act towards power for the nearest @what (0.97): a wire at its side, a
 * generator behind that, and coal in it.  It goes by what stands there.
 *
 * Returns: whether there was something to do
 */
static gboolean
wire_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *what
){
	static const gint side[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
	CraftClient *c = b->control->client;
	guint16 wire = lrg_voxel_block_registry_lookup(c->registry, "cable");
	guint16 engine = lrg_voxel_block_registry_lookup(c->registry, "combustion_generator");
	gint at[3];
	gint far[3];
	gint best = -1;
	gint best_score = -9;
	gint i;
	guint order;
	guint k;
	gboolean wired = FALSE;
	gboolean half = FALSE;
	gboolean housed = FALSE;

	if (resting(b, "wire up") || !craft_control_nearest(b->control, what, 32, TRUE, at))
		return FALSE;
	/* it stands over the cave this is: up there first (0.112).  Half an hour it
	 * put a generator beside a refinery twelve blocks over its head */
	if (at[1] - c->pos[1] > 5.0 && (craft_brain_deep_down(c) || under_ground(c)) && !resting(b, "up to the machine"))
	{
		if (++b->wire_climbs > 6)
		{
			b->wire_climbs = 0;
			rest(b, "up to the machine", RESTS);
		}
		else
		{
			climb(b, rule, NULL);
			return TRUE;
		}
	}
	else if (at[1] - c->pos[1] <= 5.0)
		b->wire_climbs = 0;
	/* a wire leads somewhere from it already: it is the generator that is out */
	for (i = 0; i < 4; i++)
	{
		gboolean one = lrg_voxel_world_get_voxel(c->world, at[0] + side[i][0], at[1], at[2] + side[i][1]) == wire;

		wired |= one;
		/* (its own work, half done: that is finished first) */
		half |= !one && lrg_voxel_world_get_voxel(c->world, at[0] + side[i][0] * 2, at[1], at[2] + side[i][1] * 2) == engine;
	}
	if (wired && !half)
	{
		if (along_the_wire(c, at, wire, engine, far))
			return stoke(b, rule, far);
	}
	/* (rock overhead, three deep and more, is a mine and no house) */
	{
		gint thick = 0;

		for (i = 1; i < 16 && thick < 3; i++)
		{
			guint16 over = lrg_voxel_world_get_voxel(c->world, at[0], at[1] + i, at[2]);
			const gchar *name = lrg_voxel_block_registry_get_name(c->registry, over);

			/* (nor is a tree a house: under one, on a slope, it found no place for
			 * the desk's generator, for an hour, 0.113) */
			if (!lrg_voxel_block_registry_is_collidable(c->registry, over) ||
			    (name != NULL && (strstr(name, "leaves") != NULL || g_str_has_suffix(name, "_log"))))
			{
				/* (one ceiling above another is a house of several floors) */
				thick = 0;
				continue;
			}
			housed = TRUE;
			thick = of_the_land(c, over) ? thick + 1 : 0;
		}
		housed = housed && thick < 3;
	}
	/* the side where most of it is there, or there is room for it */
	for (i = 0; i < 4; i++)
	{
		guint16 one = lrg_voxel_world_get_voxel(c->world, at[0] + side[i][0], at[1], at[2] + side[i][1]);
		guint16 two = lrg_voxel_world_get_voxel(c->world, at[0] + side[i][0] * 2, at[1], at[2] + side[i][1] * 2);
		gint score = (one == wire ? 2 : 0) + (two == engine ? 4 : 0);
		gint y;
		gboolean open = TRUE;

		/* (it smokes: under the sky if there is a side that is) */
		for (y = at[1] + 1; y < at[1] + 12 && open; y++)
			open = !blocked(c, at[0] + side[i][0] * 2, y, at[2] + side[i][1] * 2);
		score += open ? 1 : 0;
		/* (and on firm ground: hung onto its wire it is hard to put there, 0.112) */
		score += blocked(c, at[0] + side[i][0] * 2, at[1] - 1, at[2] + side[i][1] * 2) ? 1 : 0;

		if (b->bad_sides & (1u << i))
			continue;
		/* (earth and rock in the way are dug out, what somebody built is not;
		 * and something has to be under the generator, or it hangs in the air) */
		if ((one != wire && one != LRG_VOXEL_AIR && !of_the_land(c, one)) || (two != engine && two != LRG_VOXEL_AIR && !of_the_land(c, two)) ||
		    (!blocked(c, at[0] + side[i][0] * 2, at[1] - 1, at[2] + side[i][1] * 2) && !blocked(c, at[0] + side[i][0], at[1] - 1, at[2] + side[i][1])))
			continue;
		if ((one != wire && one != LRG_VOXEL_AIR) || (two != engine && two != LRG_VOXEL_AIR))
		{
			/* (a house is built of stone and marble as well: beside a desk under
			 * a roof nothing is dug, and elsewhere only when it has to be) */
			if (housed)
				continue;
			score -= 4;
		}
		if (score > best_score)
		{
			best = i;
			best_score = score;
		}
	}
	if (best < 0)
	{
		b->bad_sides = 0;
		rest(b, "wire up", RESTS);
		return FALSE;
	}
	b->wire_side = (guint)best;
	/* the wire first (0.100): between two machines that stood already no side was
	 * to be seen to put it against.  Where there is no ground for it, the
	 * generator, and the wire against that */
	order = blocked(c, at[0] + side[best][0], at[1] - 1, at[2] + side[best][1]) ||
	        !blocked(c, at[0] + side[best][0] * 2, at[1] - 1, at[2] + side[best][1] * 2) ? 1 : 0;
	for (k = 0; k < 2; k++)
	{
		gint part_at = (k == order) ? 2 : 1;
		const gchar *part = (part_at == 2) ? "combustion_generator" : "cable";
		JsonObject *o;

		guint16 there = lrg_voxel_world_get_voxel(c->world, at[0] + side[best][0] * part_at, at[1], at[2] + side[best][1] * part_at);

		if (there == (part_at == 2 ? engine : wire))
			continue;
		if (there != LRG_VOXEL_AIR)
		{
			o = json_object_new();
			json_object_set_double_member(o, "x", at[0] + side[best][0] * part_at);
			json_object_set_double_member(o, "y", at[1]);
			json_object_set_double_member(o, "z", at[2] + side[best][1] * part_at);
			json_object_set_double_member(o, "seconds", 30.0);
			act(b, rule, "wire up", "dig", o);
			return TRUE;
		}
		if (craft_control_count(b->control, part) == 0)
		{
			b->lacks = part;
			return obtain(b, rule, part, 1);
		}
		o = with_string("with", part);
		json_object_set_double_member(o, "x", at[0] + side[best][0] * part_at);
		json_object_set_double_member(o, "y", at[1]);
		json_object_set_double_member(o, "z", at[2] + side[best][1] * part_at);
		act(b, rule, "wire up", "place", o);
		return TRUE;
	}
	far[0] = at[0] + side[best][0] * 2;
	far[1] = at[1];
	far[2] = at[2] + side[best][1] * 2;
	return stoke(b, rule, far);
}

/* ── oil ─────────────────────────────────────────────────────────────── */

static void roam (CraftBrain *b, CraftBrainRule rule);
static void climb (CraftBrain *b, CraftBrainRule rule, const gchar *key);

/* one act towards having all of @parts (name, count, ... NULL) with it: what is
 * built at the well is brought there, not dug for beside it */
static gboolean
packs(
	CraftBrain         *b,
	CraftBrainRule      rule,
	const gchar *const *parts,
	const gint         *counts
){
	guint i;

	for (i = 0; parts[i] != NULL; i++)
	{
		gint have = craft_control_count(b->control, parts[i]);

		if (have >= counts[i])
			continue;
		b->lacks = parts[i];
		if (strcmp(parts[i], "coal") == 0 && (dig_for(b, rule, "firing", "coal", 4) || mine_towards(b, rule, "coal")))
			return TRUE;
		if (!obtain(b, rule, parts[i], (guint)(counts[i])))
		{
			/* (it was made and lies at the feet: room for it first, 0.117) */
			if (b->crammed > 0 && b->crammed < 8)
			{
				waits(b, rule);
				return TRUE;
			}
			/* (nothing of it here: elsewhere) */
			rest(b, "step", RESTS / 9);
			roam(b, CRAFT_BRAIN_RULE_ROAM);
		}
		return TRUE;
	}
	b->lacks = NULL;
	return FALSE;
}

/* a while, for what was just set going */
static void
waits(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	JsonObject *o = json_object_new();

	json_object_set_double_member(o, "seconds", 5.0);
	act(b, rule, NULL, "wait", o);
}

/* walks to a block it knows of, as near as @within; FALSE when it is there */
static gboolean
walks_to(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gdouble         x,
	gdouble         z,
	gdouble         within
){
	CraftClient *c = b->control->client;
	gdouble d = hypot(x - c->pos[0], z - c->pos[2]);
	/* (0.124: its mine ran below the pumpjack: it was there, twelve blocks too
	 * deep, climbed up and came again, for an hour) */
	const gboolean well = b->has_well && fabs(x - b->well[0] - 0.5) < 0.1 && fabs(z - b->well[2] - 0.5) < 0.1;
	JsonObject *o;

	if (d <= within + 1.0 && !(well && fabs(c->pos[1] - b->well[1]) > 5.0))
		return FALSE;
	/* (out of the mine first: from down there it dug the whole way through the
	 * rock, and was not there after two goes) */
	if (d > 12.0 && (craft_brain_deep_down(c) || under_ground(c)) && !resting(b, "surface"))
	{
		climb(b, rule, "surface");
		return TRUE;
	}
	o = json_object_new();
	json_object_set_double_member(o, "x", x);
	if (well)
		json_object_set_double_member(o, "y", b->well[1]);
	json_object_set_double_member(o, "z", z);
	json_object_set_double_member(o, "within", within);
	json_object_set_double_member(o, "seconds", CLAMP(20.0 + d / 2.5, 45.0, 180.0));
	json_object_set_boolean_member(o, "dig", TRUE);
	act(b, rule, "to the well", "walk", o);
	return TRUE;
}

/* whether @id is of a tree, or of a house: no ground for a machine */
static gboolean
grows_up(
	CraftClient *c,
	guint16      id
){
	const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);

	return name == NULL || strstr(name, "leaves") != NULL || strstr(name, "_log") != NULL || strstr(name, "planks") != NULL ||
	       strstr(name, "roof") != NULL || strstr(name, "glass") != NULL || strcmp(name, "cactus") == 0;
}

/*
 * level_site:
 *
 * Where a pumpjack goes at (@x, @z): on real ground, not in a tree top, with
 * as many sides as can be had that have room for a machine two blocks on, for
 * the generator, the tank and the refinery.  A reservoir is eight blocks across
 * to every side at the least, so any place this near is over it.
 *
 * Returns: whether there is one with a side for the generator
 */
static gboolean
level_site(
	CraftBrain *b,
	gdouble     x,
	gdouble     z,
	gint       *cell
){
	CraftClient *c = b->control->client;
	/* (it may stand in a cave below, or on a cliff above) */
	const gint high = (gint)floor(c->pos[1]) + 40;
	const gint low = (gint)floor(c->pos[1]) - 24;
	gdouble best = 0.0;
	gint dx;
	gint dz;

	for (dz = -6; dz <= 6; dz++)
		for (dx = -6; dx <= 6; dx++)
		{
			gint at[3] = { (gint)floor(x) + dx, 0, (gint)floor(z) + dz };
			gdouble score;
			guint i;

			if (dx * dx + dz * dz > 40)
				continue;
			/* the ground there: the first solid thing from above that is of the land */
			for (at[1] = high; at[1] > low; at[1]--)
				if (blocked(c, at[0], at[1] - 1, at[2]) && !grows_up(c, lrg_voxel_world_get_voxel(c->world, at[0], at[1] - 1, at[2])))
					break;
			if (at[1] <= low)
				continue;
			score = 0.0;
			for (i = 0; i < 5; i++)
			{
				/* (its own cell first, then the four sides) */
				gint k;
				gboolean fine = TRUE;

				for (k = (i == 0) ? 0 : 1; k <= ((i == 0) ? 0 : 2) && fine; k++)
				{
					gint p[2] = { at[0] + (i > 0 ? beside[i - 1][0] * k : 0), at[2] + (i > 0 ? beside[i - 1][1] * k : 0) };
					guint16 here = lrg_voxel_world_get_voxel(c->world, p[0], at[1], p[1]);

					fine = (here == LRG_VOXEL_AIR || (of_the_land(c, here) && !blocked(c, p[0], at[1], p[1]))) &&
					       !blocked(c, p[0], at[1] + 1, p[1]) && (k == 1 || blocked(c, p[0], at[1] - 1, p[1]));
				}
				if (i == 0 && !fine)
					break;
				score += (i > 0 && fine) ? 10.0 : 0.0;
			}
			/* (near the middle rather than at the edge) */
			if (score > 0.0)
				score -= hypot(dx, dz) * 0.5;
			if (score > best)
			{
				best = score;
				memcpy(cell, at, sizeof(at));
			}
		}
	return best > 0.0;
}

/* takes up a generator that stands about, or goes back for the one it set down,
 * to set it where it is wanted; FALSE when there is none, or that was just
 * tried */
static gboolean
takes_engine(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	const CraftItemDef *with = tool_for(c, "combustion_generator");
	JsonObject *o;
	gint cell[3];

	if (craft_control_count(b->control, "combustion_generator") > 0 || resting(b, "take engine"))
		return FALSE;
	if (!craft_control_nearest(b->control, "combustion_generator", 40, TRUE, cell))
	{
		const gdouble *pos = c->pos;
		gdouble away = b->has_engine ? hypot(b->engine[0] - pos[0], b->engine[2] - pos[2]) : 0.0;

		/* (there, and it is gone; or it is in another world by now) */
		if (away < 24.0 || away > ENGINE_WAY)
		{
			b->has_engine = b->has_engine && away >= 24.0;
			return FALSE;
		}
		/* (called off by an enemy it is still the way: a moment later, not another
		 * generator.  Lamps in the bag and a hundred blocks from the one it had,
		 * it spent half an hour on the iron for a second, 0.104) */
		if (resting(b, "to the engine"))
		{
			if (b->engine_goes > 6)
				return FALSE;
			waits(b, rule);
			return TRUE;
		}
		if (b->engine_goes > 6)
		{
			b->engine_goes = 0;
			b->has_engine = FALSE;
			return FALSE;
		}
		b->engine_goes++;
		/* over the ground: a tunnel of a hundred blocks ran into a cave, then a
		 * lake, and wore out two pickaxes */
		if (craft_brain_deep_down(c) || under_ground(c))
		{
			climb(b, rule, NULL);
			return TRUE;
		}
		o = json_object_new();
		json_object_set_double_member(o, "x", b->engine[0]);
		json_object_set_double_member(o, "z", b->engine[2]);
		json_object_set_double_member(o, "within", 4.0);
		json_object_set_double_member(o, "seconds", 180.0);
		json_object_set_boolean_member(o, "dig", b->engine_goes % 2u == 0);
		act(b, rule, "to the engine", "walk", o);
		return TRUE;
	}
	rest(b, "take engine", RESTS);
	o = with_string("block", "combustion_generator");
	json_object_set_int_member(o, "count", 1);
	json_object_set_double_member(o, "seconds", 40.0);
	if (with != NULL)
		json_object_set_string_member(o, "with", with->name);
	act(b, rule, NULL, "dig", o);
	return TRUE;
}

/* @what at @cell; wire_up() begins afresh there */
static void
sets_at(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *key,
	const gchar    *what,
	const gint     *cell
){
	JsonObject *o = with_string("with", what);

	json_object_set_double_member(o, "x", cell[0]);
	json_object_set_double_member(o, "y", cell[1]);
	json_object_set_double_member(o, "z", cell[2]);
	b->bad_sides = 0;
	g_hash_table_remove(b->rests, "stoke");
	g_hash_table_remove(b->rests, "wire up");
	act(b, rule, key, "place", o);
}

/*
 * waits_by:
 *
 * Nothing is to be done about a machine for the moment: beside it, or back to
 * it first (0.112).  It had dug forty blocks off for the night, its refinery
 * was not near any more, and it waited there for that, day after day.
 */
static void
waits_by(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gint     *at
){
	CraftClient *c = b->control->client;
	gdouble off = hypot(at[0] + 0.5 - c->pos[0], at[2] + 0.5 - c->pos[2]);

	if (off > 16.0 || fabs(at[1] - c->pos[1]) > 8.0)
	{
		/* (a pond overhead is no rock, and the way there digs into it: climbing
		 * goes round water) */
		if (at[1] - c->pos[1] > 5.0 && (craft_brain_deep_down(c) || under_ground(c) || resting(b, "to the well")) && !resting(b, "surface"))
		{
			climb(b, rule, "surface");
			return;
		}
		if (!resting(b, "to the well") && walks_to(b, rule, at[0] + 0.5, at[2] + 0.5, 3.0))
			return;
	}
	waits(b, rule);
}

/*
 * drill:
 *
 * One act towards a pumpjack that pumps (0.100): everything for it in the bag
 * first, then the prospector, the way to where its marker leads, the pumpjack
 * there, and power for it.
 */
static void
drill(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gboolean        there,
	gdouble         x,
	gdouble         z
){
	static const gchar *const parts[] = { "prospector", "pumpjack", "combustion_generator", "cable", "coal", NULL };
	static const gint counts[] = { 1, 1, 1, 1, 2 };
	CraftClient *c = b->control->client;
	gint cell[3];

	/* (nowhere to stand one there: as if nothing were known) */
	if (there && x == b->no_site[0] && z == b->no_site[1])
		there = FALSE;
	/* 1. it stands: power is what it wants */
	if (b->has_well && lrg_voxel_world_get_voxel(c->world, b->well[0], b->well[1], b->well[2]) == lrg_voxel_block_registry_lookup(c->registry, "pumpjack") &&
	    craft_control_nearest(b->control, "pumpjack", 32, TRUE, cell))
	{
		if (!wire_up(b, rule, "pumpjack"))
			waits_by(b, rule, b->well);
		return;
	}
	/* 2. the generator that lit the lamp is as good as another */
	if (takes_engine(b, rule))
		return;
	if (packs(b, rule, parts, counts))
		return;
	/* 3. where to */
	if (!there)
	{
		JsonObject *o;

		if (resting(b, "prospect"))
		{
			roam(b, CRAFT_BRAIN_RULE_ROAM);
			return;
		}
		rest(b, "prospect", 20 * G_USEC_PER_SEC);
		o = with_string("with", "prospector");
		json_object_set_boolean_member(o, "up", TRUE);
		act(b, rule, NULL, "use", o);
		return;
	}
	/* (no way to there: from another side in a while) */
	if (hypot(x - c->pos[0], z - c->pos[2]) > 5.0)
	{
		if (resting(b, "to the well") || !walks_to(b, rule, x, z, 3.0))
			roam(b, CRAFT_BRAIN_RULE_ROAM);
		return;
	}
	/* 4. and down with it */
	if (!resting(b, "place well") && level_site(b, x, z, cell))
	{
		memcpy(b->well, cell, sizeof(b->well));
		b->has_well = TRUE;
		sets_at(b, rule, "place well", "pumpjack", cell);
		return;
	}
	b->no_site[0] = x;
	b->no_site[1] = z;
	note(b, "no level ground over the oil at %.0f %.0f", x, z);
	roam(b, CRAFT_BRAIN_RULE_ROAM);
}

/*
 * knows_well:
 *
 * The pumpjack it works with: the one it set up, or after a new start the one
 * that stands about (0.108: beside its own it made another).
 *
 * Returns: whether there is one
 */
static gboolean
knows_well(
	CraftBrain *b
){
	if (!b->has_well && !resting(b, "look for the well"))
	{
		rest(b, "look for the well", 15 * G_USEC_PER_SEC);
		b->has_well = craft_control_nearest(b->control, "pumpjack", 64, FALSE, b->well);
		/* (0.125: gone, and it does not know that there ever was one: where a
		 * pipe from its refinery or its tank ends in nothing) */
		if (!b->has_well)
		{
			static const gchar *const ends[] = { "refinery", "tank" };
			CraftClient *c = b->control->client;
			guint16 pipe = lrg_voxel_block_registry_lookup(c->registry, "pipe");
			gint at[3];
			guint i;

			for (i = 0; i < 8 && !b->has_well; i++)
				if (craft_control_nearest(b->control, ends[i / 4u], 64, FALSE, at) &&
				    lrg_voxel_world_get_voxel(c->world, at[0] + beside[i % 4u][0], at[1], at[2] + beside[i % 4u][1]) == pipe &&
				    lrg_voxel_world_get_voxel(c->world, at[0] + beside[i % 4u][0] * 2, at[1], at[2] + beside[i % 4u][1] * 2) == LRG_VOXEL_AIR)
				{
					b->well[0] = at[0] + beside[i % 4u][0] * 2;
					b->well[1] = at[1];
					b->well[2] = at[2] + beside[i % 4u][1] * 2;
					b->has_well = TRUE;
				}
		}
	}
	return b->has_well;
}

/*
 * pipe_up:
 *
 * One act towards @what two blocks from the pumpjack, with a pipe between
 * (0.100): the tank, and the refinery, which gets power as well.
 *
 * Returns: whether there is a well to do that at
 */
static gboolean
pipe_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *what
){
	static const gchar *const tank[] = { "tank", "pipe", NULL };
	static const gchar *const plant[] = { "refinery", "pipe", "combustion_generator", "cable", "coal", NULL };
	static const gint counts[] = { 1, 1, 1, 1, 2 };
	CraftClient *c = b->control->client;
	const gboolean refines = g_strcmp0(what, "refinery") == 0;
	guint16 pipe = lrg_voxel_block_registry_lookup(c->registry, "pipe");
	guint16 it = (what != NULL) ? lrg_voxel_block_registry_lookup(c->registry, what) : LRG_VOXEL_AIR;
	guint i;
	gint k;

	if (what == NULL || !knows_well(b) || hypot(b->well[0] - c->pos[0], b->well[2] - c->pos[2]) > 600.0 || resting(b, "pipe up"))
		return FALSE;
	/* (0.124: a bolt burnt out its pumpjack, and it stood by the refinery for an
	 * hour and a half, waiting for crude: another one in its place) */
	if (hypot(b->well[0] - c->pos[0], b->well[2] - c->pos[2]) < 20.0 && !resting(b, "place well") &&
	    lrg_voxel_world_get_voxel(c->world, b->well[0], b->well[1], b->well[2]) != lrg_voxel_block_registry_lookup(c->registry, "pumpjack"))
	{
		if (craft_control_count(b->control, "pumpjack") == 0)
		{
			if (!resting(b, "well gone"))
				note(b, "the pumpjack is gone from %d %d %d: another one", b->well[0], b->well[1], b->well[2]);
			rest(b, "well gone", 20 * 60 * (gint64)G_USEC_PER_SEC);
		}
		else if (hypot(b->well[0] - c->pos[0], b->well[2] - c->pos[2]) <= 5.0)
		{
			sets_at(b, rule, "place well", "pumpjack", b->well);
			return TRUE;
		}
	}
	if (resting(b, "well gone") && craft_control_count(b->control, "pumpjack") == 0 &&
	    lrg_voxel_world_get_voxel(c->world, b->well[0], b->well[1], b->well[2]) != lrg_voxel_block_registry_lookup(c->registry, "pumpjack"))
	{
		if (!obtain(b, rule, "pumpjack", 1))
			roam(b, CRAFT_BRAIN_RULE_ROAM);
		return TRUE;
	}
	if (resting(b, "well gone") && craft_control_count(b->control, "pumpjack") > 0)
	{
		if (walks_to(b, rule, b->well[0] + 0.5, b->well[2] + 0.5, 3.0))
			return TRUE;
		g_hash_table_remove(b->rests, "well gone");
	}
	/* (something stood in the way of it: in a moment, and there; set down
	 * anywhere else it is of no use) */
	if (resting(b, "place pipes"))
	{
		waits(b, rule);
		return TRUE;
	}
	/* it stands: what is left is its power */
	for (i = 0; i < 4 && refines; i++)
		if (lrg_voxel_world_get_voxel(c->world, b->well[0] + beside[i][0] * 2, b->well[1], b->well[2] + beside[i][1] * 2) == it)
		{
			if (!wire_up(b, rule, what))
				waits_by(b, rule, b->well);
			return TRUE;
		}
	if (packs(b, rule, refines ? plant : tank, counts))
		return TRUE;
	if (hypot(b->well[0] - c->pos[0], b->well[2] - c->pos[2]) > 6.0)
	{
		if (b->rig_tries++ > 8 || resting(b, "to the well") || !walks_to(b, rule, b->well[0] + 0.5, b->well[2] + 0.5, 3.0))
		{
			b->rig_tries = 0;
			rest(b, "pipe up", RESTS);
			return FALSE;
		}
		return TRUE;
	}
	b->rig_tries = 0;
	/* a side with a pipe and nothing behind it, else one with room for both */
	for (k = 0; k < 8; k++)
	{
		const gint *s = beside[k % 4];
		gint one[3] = { b->well[0] + s[0], b->well[1], b->well[2] + s[1] };
		gint two[3] = { b->well[0] + s[0] * 2, b->well[1], b->well[2] + s[1] * 2 };
		guint16 a = lrg_voxel_world_get_voxel(c->world, one[0], one[1], one[2]);
		guint16 z = lrg_voxel_world_get_voxel(c->world, two[0], two[1], two[2]);
		const gint *at = (a == pipe) ? two : one;
		JsonObject *o;

		if ((k < 4) != (a == pipe) || (a != pipe && a != LRG_VOXEL_AIR && !of_the_land(c, a)) ||
		    (z != LRG_VOXEL_AIR && !of_the_land(c, z)) || !blocked(c, two[0], two[1] - 1, two[2]))
			continue;
		/* (the ground is not level: what is in the way goes) */
		o = (z != LRG_VOXEL_AIR || (a != pipe && a != LRG_VOXEL_AIR)) ? json_object_new() : with_string("with", (a == pipe) ? what : "pipe");
		if (z != LRG_VOXEL_AIR)
			at = two;
		json_object_set_double_member(o, "x", at[0]);
		json_object_set_double_member(o, "y", at[1]);
		json_object_set_double_member(o, "z", at[2]);
		if (z != LRG_VOXEL_AIR || (a != pipe && a != LRG_VOXEL_AIR))
		{
			json_object_set_double_member(o, "seconds", 30.0);
			act(b, rule, "place pipes", "dig", o);
		}
		else
		{
			b->bad_sides = 0;
			g_hash_table_remove(b->rests, "stoke");
			g_hash_table_remove(b->rests, "wire up");
			act(b, rule, "place pipes", "place", o);
		}
		return TRUE;
	}
	rest(b, "pipe up", RESTS);
	return FALSE;
}

static gboolean
take_out(
	CraftBrain *b,
	guint16     item
);

/* ── from oil to rubber ──────────────────────────────────────────────── */

/* what each piece is, and which one it has to touch: -1 the refinery */
static const struct { const gchar *block; gint at; } works[CRAFT_BRAIN_WORKS] = {
	/* (one to three pipes: with wire on two of the refinery's sides there is no
	 * room for a machine right beside it) */
	{ "pipe", -1 }, { "pipe", 0 }, { "pipe", 1 }, { "cracker", 2 }, { "pipe", 3 }, { "chemical_plant", 4 },
	/* (15 kW are two generators, and more than AC wire carries) */
	{ "industrial_cable", 3 }, { "combustion_generator", 6 }, { "combustion_generator", 6 },
	{ "industrial_cable", 5 }, { "combustion_generator", 9 }
};

typedef struct
{
	const guint8 *cells;
	gint          size;
	gint          at[CRAFT_BRAIN_WORKS][2];
	gint          best[CRAFT_BRAIN_WORKS][2];
	guint         cost;
	gboolean      begun;      /* a cracker stands there */
} Layout;

/* whether the cell beside (@x, @z) holds @what */
static gboolean
touches(
	const Layout *l,
	gint          x,
	gint          z,
	guint8        what
){
	guint i;

	for (i = 0; i < 4; i++)
	{
		gint nx = x + beside[i][0];
		gint nz = z + beside[i][1];

		if (nx >= 0 && nz >= 0 && nx < l->size && nz < l->size && l->cells[nz * l->size + nx] == what)
			return TRUE;
	}
	return FALSE;
}

/* whether (@x, @z) lies beside the piece @k, -1 the refinery in the middle */
static gboolean
is_beside(
	const Layout *l,
	gint          x,
	gint          z,
	gint          k
){
	gint ox = (k < 0) ? l->size / 2 : l->at[k][0];
	gint oz = (k < 0) ? l->size / 2 : l->at[k][1];

	return ABS(x - ox) + ABS(z - oz) == 1;
}

/* whether (@x, @z) lies beside one of the pieces @a to @b */
static gboolean
beside_any(
	const Layout *l,
	gint          x,
	gint          z,
	gint          a,
	gint          b
){
	gint k;

	for (k = a; k <= b; k++)
		if (is_beside(l, x, z, k))
			return TRUE;
	return FALSE;
}

/* whether the piece @k may go to (@x, @z), a cell of @cell, as far as what is
 * there already and what was laid before it are concerned; @stands: it is that
 * very piece, half of it was built when the game was started anew */
static gboolean
goes_there(
	const Layout *l,
	guint         k,
	gint          x,
	gint          z,
	guint8        cell,
	gboolean     *stands
){
	const gchar *what = works[k].block;
	const gboolean pipe = strcmp(what, "pipe") == 0;
	const gboolean wire = strcmp(what, "industrial_cable") == 0;
	const gboolean engine = strcmp(what, "combustion_generator") == 0;
	guint i;

	*stands = (k == 3 && cell == CRAFT_BRAIN_CELL_CRACKER) || (k == 5 && cell == CRAFT_BRAIN_CELL_PLANT) ||
	          /* (not the one the crude comes in by) */
	          (pipe && cell == CRAFT_BRAIN_CELL_PIPE && l->begun && !touches(l, x, z, CRAFT_BRAIN_CELL_FLUID)) ||
	          (wire && cell == CRAFT_BRAIN_CELL_CABLE) ||
	          /* (nor the refinery's own generator: that hangs on wire that would melt) */
	          (engine && cell == CRAFT_BRAIN_CELL_ENGINE && !touches(l, x, z, CRAFT_BRAIN_CELL_WIRE));
	if (!*stands && cell != CRAFT_BRAIN_CELL_OPEN && cell != CRAFT_BRAIN_CELL_EARTH && cell != CRAFT_BRAIN_CELL_HOLLOW)
		return FALSE;
	/* 1. what is there already: pipes that touch are one, and so are wires */
	if (!*stands && pipe)
	{
		if (touches(l, x, z, CRAFT_BRAIN_CELL_FLUID) || touches(l, x, z, CRAFT_BRAIN_CELL_ENGINE))
			return FALSE;
		for (i = 0; i < 4; i++)
		{
			gint nx = x + beside[i][0];
			gint nz = z + beside[i][1];

			if (nx < 0 || nz < 0 || nx >= l->size || nz >= l->size || l->cells[nz * l->size + nx] != CRAFT_BRAIN_CELL_PIPE)
				continue;
			/* (but for the one it goes on from) */
			if (k == 0 || k == 4 || nx != l->at[k - 1][0] || nz != l->at[k - 1][1])
				return FALSE;
		}
	}
	if (!*stands && !pipe && touches(l, x, z, CRAFT_BRAIN_CELL_WIRE))
		return FALSE;
	if (!*stands && wire && (touches(l, x, z, CRAFT_BRAIN_CELL_CABLE) || touches(l, x, z, CRAFT_BRAIN_CELL_ENGINE)))
		return FALSE;
	/* (a generator beside a pipe drinks what is in it) */
	if (!*stands && engine && touches(l, x, z, CRAFT_BRAIN_CELL_PIPE))
		return FALSE;
	/* 2. what was laid before it */
	switch (k)
	{
	case 4:
		return !beside_any(l, x, z, -1, 2);
	case 5:
		return !beside_any(l, x, z, 0, 2);
	case 6:
		return !is_beside(l, x, z, -1) && !is_beside(l, x, z, 5);
	case 7:
	case 8:
		return !beside_any(l, x, z, 0, 2) && !is_beside(l, x, z, 4);
	case 9:
		return !is_beside(l, x, z, -1) && !is_beside(l, x, z, 3) && !beside_any(l, x, z, 6, 8);
	case 10:
		return !beside_any(l, x, z, 0, 2) && !is_beside(l, x, z, 4) && !is_beside(l, x, z, 6);
	default:
		return TRUE;
	}
}

/* the pieces from @k on, each beside the one it belongs to and clear of what it
 * must not touch */
static void
lay(
	Layout *l,
	guint   k,
	guint   cost
){
	gint from[2];
	guint i;

	if (cost >= l->cost)
		return;
	if (k == CRAFT_BRAIN_WORKS)
	{
		l->cost = cost;
		memcpy(l->best, l->at, sizeof(l->best));
		return;
	}
	from[0] = (works[k].at < 0) ? l->size / 2 : l->at[works[k].at][0];
	from[1] = (works[k].at < 0) ? l->size / 2 : l->at[works[k].at][1];
	/* (a pipe less: the second and the third lie where the one before does) */
	if (k == 1 || k == 2)
	{
		memcpy(l->at[k], l->at[k - 1], sizeof(l->at[k]));
		lay(l, k + 1, cost);
	}
	for (i = 0; i < 4; i++)
	{
		gint x = from[0] + beside[i][0];
		gint z = from[1] + beside[i][1];
		gboolean stands;
		guint8 cell;
		guint n;

		if (x < 0 || z < 0 || x >= l->size || z >= l->size || (x == l->size / 2 && z == l->size / 2))
			continue;
		for (n = 0; n < k && (l->at[n][0] != x || l->at[n][1] != z); n++)
			;
		cell = l->cells[z * l->size + x];
		if (n < k || !goes_there(l, k, x, z, cell, &stands))
			continue;
		l->at[k][0] = x;
		l->at[k][1] = z;
		lay(l, k + 1, cost + (stands ? 0 : (cell == CRAFT_BRAIN_CELL_EARTH) ? 3 : (cell == CRAFT_BRAIN_CELL_HOLLOW) ? 4 : 1));
	}
}

/**
 * craft_brain_lay_out: (skip)
 * @cells: (array): @size times @size of #CraftBrainCell, the refinery in the middle
 * @size: how many cells a side has, an odd number
 * @out: (out caller-allocates): where each piece goes, cell X and Z
 *
 * Finds room for a cracker and a chemical plant beside a refinery, with the
 * pipes between them, industrial cable and three generators (0.117); what
 * stands of it already is built on, and the least is dug.
 *
 * Returns: whether there is room for all of it
 */
gboolean
craft_brain_lay_out(
	const guint8 *cells,
	gint          size,
	gint          out[CRAFT_BRAIN_WORKS][2]
){
	Layout l;

	memset(&l, 0, sizeof(l));
	l.cells = cells;
	l.size = size;
	l.cost = G_MAXUINT;
	l.begun = memchr(cells, CRAFT_BRAIN_CELL_CRACKER, (gsize)(size * size)) != NULL;
	lay(&l, 0, 0);
	if (l.cost == G_MAXUINT)
		return FALSE;
	memcpy(out, l.best, sizeof(l.best));
	return TRUE;
}

/* looks at the ground about the refinery at @at, and plans it there */
static gboolean
plans_works(
	CraftBrain *b,
	const gint *at
){
	enum { SIZE = 17 };
	CraftClient *c = b->control->client;
	guint8 cells[SIZE * SIZE];
	gint out[CRAFT_BRAIN_WORKS][2];
	gint x;
	gint z;
	guint i;

	for (z = 0; z < SIZE; z++)
		for (x = 0; x < SIZE; x++)
		{
			const gint wx = at[0] + x - SIZE / 2;
			const gint wz = at[2] + z - SIZE / 2;
			const guint16 id = lrg_voxel_world_get_voxel(c->world, wx, at[1], wz);
			const gchar *name = lrg_voxel_block_registry_get_name(c->registry, id);
			const gboolean firm = blocked(c, wx, at[1] - 1, wz) && !blocked(c, wx, at[1] + 1, wz);
			guint8 cell = CRAFT_BRAIN_CELL_SHUT;

			if (name == NULL)
				;
			else if (strcmp(name, "cracker") == 0)
				cell = CRAFT_BRAIN_CELL_CRACKER;
			else if (strcmp(name, "chemical_plant") == 0)
				cell = CRAFT_BRAIN_CELL_PLANT;
			else if (strcmp(name, "pipe") == 0)
				cell = CRAFT_BRAIN_CELL_PIPE;
			else if (strcmp(name, "industrial_cable") == 0)
				cell = CRAFT_BRAIN_CELL_CABLE;
			else if (strcmp(name, "cable") == 0)
				cell = CRAFT_BRAIN_CELL_WIRE;
			else if (strcmp(name, "combustion_generator") == 0)
				cell = CRAFT_BRAIN_CELL_ENGINE;
			else if (strcmp(name, "pumpjack") == 0 || strcmp(name, "tank") == 0)
				cell = CRAFT_BRAIN_CELL_FLUID;
			else if (firm && (id == LRG_VOXEL_AIR || (of_the_land(c, id) && !blocked(c, wx, at[1], wz))))
				cell = CRAFT_BRAIN_CELL_OPEN;
			else if (firm && of_the_land(c, id))
				cell = CRAFT_BRAIN_CELL_EARTH;
			/* (over a drop: a stone goes under it first) */
			else if (id == LRG_VOXEL_AIR && !blocked(c, wx, at[1] + 1, wz))
				cell = CRAFT_BRAIN_CELL_HOLLOW;
			for (i = 0; i < MIN(b->works_n_bad, G_N_ELEMENTS(b->works_bad)); i++)
				if (b->works_bad[i][0] == wx && b->works_bad[i][1] == wz && cell != CRAFT_BRAIN_CELL_CRACKER && cell != CRAFT_BRAIN_CELL_PLANT)
					cell = CRAFT_BRAIN_CELL_SHUT;
			cells[z * SIZE + x] = cell;
		}
	if (!craft_brain_lay_out(cells, SIZE, out))
	{
		/* (what it saw, for whoever reads the journal: . free, , earth, # shut,
		 * _ over a drop, then
		 * pipe, thin wire, cable, what has crude in it, generator) */
		for (z = 0; z < SIZE; z++)
		{
			gchar row[SIZE + 1];

			for (x = 0; x < SIZE; x++)
				row[x] = ".,#pwcfgCP_"[cells[z * SIZE + x]];
			row[SIZE / 2] = (z == SIZE / 2) ? 'R' : row[SIZE / 2];
			row[SIZE] = '\0';
			note(b, "ground %s", row);
		}
		return FALSE;
	}
	for (i = 0; i < CRAFT_BRAIN_WORKS; i++)
	{
		b->works[i][0] = at[0] + out[i][0] - SIZE / 2;
		b->works[i][1] = at[1];
		b->works[i][2] = at[2] + out[i][1] - SIZE / 2;
	}
	b->works_set = TRUE;
	return TRUE;
}

/*
 * plant_window:
 *
 * The chemical plant is open (0.117): sulfur in, rubber out, and plastic out,
 * which it makes when the ethylene is there before the sulfur, and with which
 * in its way it makes no rubber.
 *
 * Returns: whether there was something to do in it
 */
static gboolean
plant_window(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const guint16 sulfur = craft_item_registry_lookup(c->items, "sulfur");
	const guint16 rubber = craft_item_registry_lookup(c->items, "rubber");
	/* (no sulfur in it when it is plastic that is wanted) */
	const gboolean enough = !b->works_rubber || craft_control_count(b->control, "rubber") >= RUBBER_WANTED;
	gboolean in = FALSE;
	guint i;

	if (take_out(b, rubber))
	{
		b->works_goes = 0;
		return TRUE;
	}
	if (take_out(b, craft_item_registry_lookup(c->items, "plastic")))
	{
		b->works_goes = 0;
		return TRUE;
	}
	for (i = 0; i < c->container_size; i++)
		in |= !craft_item_stack_is_empty(&c->container[i]) && c->container[i].item == sulfur;
	b->works_sour = in;
	b->works_seen = TRUE;
	/* (what is left of it is wanted for batteries) */
	if (enough && in && take_out(b, sulfur))
		return TRUE;
	if (!enough && !in && craft_control_count(b->control, "sulfur") > 0 && !resting(b, "sulfur in"))
	{
		JsonObject *o = with_string("item", "sulfur");

		rest(b, "sulfur in", 10 * G_USEC_PER_SEC);
		json_object_set_boolean_member(o, "shift", TRUE);
		json_object_set_boolean_member(o, "own", TRUE);
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
		return TRUE;
	}
	b->work_taken = 0;
	b->planting = FALSE;
	return FALSE;
}

/*
 * cracks_oil:
 *
 * One act towards rubber (0.117): a cracker on a pipe from its refinery, a
 * chemical plant on a pipe from that, power for both, and sulfur in the plant.
 * It walked over the hills for an hour for three pieces of rubber, with
 * everything else a robot takes in its bag.
 *
 * Returns: whether it does something about it
 */
static gboolean
cracks_oil(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *out
){
	static const gchar *const parts[] = { "cracker", "chemical_plant", "pipe", "industrial_cable", "combustion_generator", "sulfur", "coal", "cobblestone", NULL };
	CraftClient *c = b->control->client;
	JsonObject *o;
	static const guint ends[] = { 4, 6, 9, CRAFT_BRAIN_WORKS };
	gint counts[] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	gint at[3];
	gint fire[3];
	gdouble x = 0.0;
	gdouble z = 0.0;
	guint i;
	guint k;
	gboolean near;

	if (c->grid_on || resting(b, "cracks") || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
		return FALSE;
	b->works_rubber = strcmp(out, "rubber") == 0;
	near = craft_control_nearest(b->control, "refinery", 24, TRUE, at);
	if (!near && !own_at(b, "refinery", &x, &z))
	{
		if (rebuilds(b, rule))
			return TRUE;
		if (!knows_well(b))
			return FALSE;
		x = b->well[0] + 0.5;
		z = b->well[2] + 0.5;
	}
	/* (0.118: a look at what stands there already, when it is not far.  After a
	 * new start it made a second cracker down in its mine, twenty blocks from
	 * the first) */
	if (!near && !b->works_set && hypot(x - c->pos[0], z - c->pos[2]) < 160.0)
	{
		/* (it may be right overhead) */
		if (craft_brain_deep_down(c) && !resting(b, "surface"))
		{
			climb(b, rule, "surface");
			return TRUE;
		}
		if (!resting(b, "to the well") && walks_to(b, rule, x, z, 6.0))
			return TRUE;
	}
	/* 1. where it all goes; what stands is not made again */
	if (near && (!b->works_set || hypot(b->works[0][0] - at[0], b->works[0][2] - at[2]) > 1.5) && !plans_works(b, at))
	{
		note(b, "no room for a cracker beside the refinery");
		b->works_n_bad = 0;
		rest(b, "cracks", 10 * RESTS);
		return FALSE;
	}
	/* part by part (the bag does not hold all of it): the cracker and the way to
	 * it, the plant, power for the one and for the other */
	if (near)
		b->works_stage = G_N_ELEMENTS(ends);
	for (i = CRAFT_BRAIN_WORKS; near && i-- > 0;)
	{
		/* (a shorter pipe: two of them in one place) */
		if (lrg_voxel_world_get_voxel(c->world, b->works[i][0], b->works[i][1], b->works[i][2]) == lrg_voxel_block_registry_lookup(c->registry, works[i].block))
			continue;
		for (k = 0; i >= ends[k]; k++)
			;
		b->works_stage = k;
	}
	for (i = 0; i < CRAFT_BRAIN_WORKS; i++)
	{
		if (b->works_stage >= G_N_ELEMENTS(ends) || i >= ends[b->works_stage] || (b->works_stage > 0 && i < ends[b->works_stage - 1]))
			continue;
		if (near && ((i > 0 && memcmp(b->works[i], b->works[i - 1], sizeof(b->works[i])) == 0) ||
		             lrg_voxel_world_get_voxel(c->world, b->works[i][0], b->works[i][1], b->works[i][2]) == lrg_voxel_block_registry_lookup(c->registry, works[i].block)))
			continue;
		for (k = 0; parts[k] != NULL; k++)
			if (strcmp(parts[k], works[i].block) == 0)
				counts[k]++;
	}
	/* (and ground for all of it first: with the machines before them the last
	 * cells over a drop could not be seen any more) */
	for (i = 0; near && i < CRAFT_BRAIN_WORKS; i++)
		counts[7] += lrg_voxel_world_get_voxel(c->world, b->works[i][0], b->works[i][1], b->works[i][2]) != lrg_voxel_block_registry_lookup(c->registry, works[i].block) &&
		             (i == 0 || memcmp(b->works[i], b->works[i - 1], sizeof(b->works[i])) != 0) && !blocked(c, b->works[i][0], b->works[i][1] - 1, b->works[i][2]);
	/* (0.118: what is in the plant already: after a new start it went a hundred
	 * blocks down for sulfur, with nine pieces of it in there) */
	if (near && b->works_stage >= G_N_ELEMENTS(ends) && !b->works_seen && !resting(b, "first look"))
	{
		rest(b, "first look", 30 * G_USEC_PER_SEC);
		b->planting = TRUE;
		o = json_object_new();
		json_object_set_double_member(o, "x", b->works[5][0]);
		json_object_set_double_member(o, "y", b->works[5][1]);
		json_object_set_double_member(o, "z", b->works[5][2]);
		act(b, rule, NULL, "use", o);
		return TRUE;
	}
	/* (what burns and what goes into the plant, when all of it stands; after that
	 * it lies in there) */
	if (b->works_stage >= G_N_ELEMENTS(ends) && !b->works_fed)
	{
		counts[5] = (b->works_rubber && !b->works_sour) ? 2 : 0;
		counts[6] = 8;
	}
	b->building = near;
	if (packs(b, rule, parts, counts))
	{
		b->building = FALSE;
		return TRUE;
	}
	b->building = FALSE;
	b->works_fed = b->works_stage >= G_N_ELEMENTS(ends);
	/* 2. there with it */
	if (!near)
	{
		gdouble away = hypot(x - c->pos[0], z - c->pos[2]);

		/* (0.118: through the rock a walk is not done in its time.  With the coal
		 * for it in the bag it let its works be after one, twenty blocks short of
		 * them, and went to look for iron) */
		if (resting(b, "to the well") && away < OWN_FAR && b->works_trips < 6)
		{
			b->works_trips = (b->works_away > 0.0 && away < b->works_away - 8.0) ? 1 : b->works_trips + 1;
			b->works_away = away;
			g_hash_table_remove(b->rests, "to the well");
		}
		if (away < OWN_FAR && !resting(b, "to the well") && walks_to(b, rule, x, z, 6.0))
			return TRUE;
		/* (right over it, or under it) */
		if (away <= 7.0 && craft_brain_deep_down(c) && !resting(b, "surface"))
		{
			climb(b, rule, "surface");
			return TRUE;
		}
		b->works_trips = 0;
		b->works_away = 0.0;
		rest(b, "cracks", 3 * RESTS);
		return FALSE;
	}
	b->works_trips = 0;
	b->works_away = 0.0;
	if (puts_up_rod(b, rule, at))
		return TRUE;
	/* 3. piece by piece, each against the one before it */
	for (k = 0; k < 2 * CRAFT_BRAIN_WORKS; k++)
	{
		const gboolean ground = k < CRAFT_BRAIN_WORKS;
		guint16 id;

		i = k % CRAFT_BRAIN_WORKS;
		id = lrg_voxel_world_get_voxel(c->world, b->works[i][0], b->works[i][1], b->works[i][2]);
		if ((ground && blocked(c, b->works[i][0], b->works[i][1] - 1, b->works[i][2])) || id == lrg_voxel_block_registry_lookup(c->registry, works[i].block))
			continue;
		if (resting(b, "place works"))
		{
			/* (0.118: it could not get there from where it stood, and took that for
			 * a bad cell: a second cracker went up beside the first, and filled
			 * itself with all the heavy oil there was) */
			if (hypot(b->works[i][0] + 0.5 - c->pos[0], b->works[i][2] + 0.5 - c->pos[2]) > 7.0 && !resting(b, "to the works"))
			{
				rest(b, "to the works", 20 * G_USEC_PER_SEC);
				g_hash_table_remove(b->rests, "place works");
				if (walks_to(b, rule, at[0] + 0.5, at[2] + 0.5, 4.0))
					return TRUE;
			}
			/* (a cow in the way; or no side to be seen: then not in that cell) */
			if (++b->works_tries % 5u == 0u)
			{
				b->works_bad[b->works_n_bad % G_N_ELEMENTS(b->works_bad)][0] = b->works[i][0];
				b->works_bad[b->works_n_bad % G_N_ELEMENTS(b->works_bad)][1] = b->works[i][2];
				b->works_n_bad++;
				b->works_set = FALSE;
				g_hash_table_remove(b->rests, "place works");
			}
			waits(b, rule);
			return TRUE;
		}
		/* (over a drop: ground for it first, against what is under the one before) */
		if (ground)
		{
			o = with_string("with", "cobblestone");
			json_object_set_double_member(o, "x", b->works[i][0]);
			json_object_set_double_member(o, "y", b->works[i][1] - 1);
			json_object_set_double_member(o, "z", b->works[i][2]);
			act(b, rule, "place works", "place", o);
			return TRUE;
		}
		if (id == LRG_VOXEL_AIR || !blocked(c, b->works[i][0], b->works[i][1], b->works[i][2]))
			o = with_string("with", works[i].block);
		else
		{
			o = json_object_new();
			json_object_set_double_member(o, "seconds", 30.0);
		}
		json_object_set_double_member(o, "x", b->works[i][0]);
		json_object_set_double_member(o, "y", b->works[i][1]);
		json_object_set_double_member(o, "z", b->works[i][2]);
		act(b, rule, "place works", json_object_has_member(o, "with") ? "place" : "dig", o);
		return TRUE;
	}
	b->works_tries = 0;
	/* 4. coal in each of its generators, and in those of the refinery and the pump:
	 * the refinery's first (0.118).  It stood cold, and the cracker, with all the
	 * coal, got no more oil out of it */
	if (!resting(b, "lit refinery") && craft_control_count(b->control, "coal") > 0 &&
	    along_the_wire(c, at, lrg_voxel_block_registry_lookup(c->registry, "cable"), lrg_voxel_block_registry_lookup(c->registry, "combustion_generator"), fire))
	{
		g_hash_table_remove(b->rests, "stoke");
		rest(b, "lit refinery", 4 * 60 * G_USEC_PER_SEC);
		b->halves = (craft_control_count(b->control, "coal") >= 2) ? 1 : 0;
		if (stoke(b, rule, fire))
			return TRUE;
		b->halves = 0;
	}
	for (i = 0; i < CRAFT_BRAIN_WORKS; i++)
	{
		g_autofree gchar *lit = g_strdup_printf("lit %u", i);

		if (strcmp(works[i].block, "combustion_generator") != 0 || resting(b, lit))
			continue;
		g_hash_table_remove(b->rests, "stoke");
		rest(b, lit, 4 * 60 * G_USEC_PER_SEC);
		/* (a whole stack went into the first, and the last stood cold) */
		b->halves = (craft_control_count(b->control, "coal") >= 2) ? 1 : 0;
		if (stoke(b, rule, b->works[i]))
			return TRUE;
		b->halves = 0;
	}
	/* (nothing for two minutes: the fires are out, most likely.  Coal was
	 * fetched for them once, and with two pieces of rubber of three it stood
	 * before a cold plant until the end, 0.118) */
	if (++b->works_goes % 24u == 0u)
	{
		b->works_fed = FALSE;
		b->works_seen = FALSE;
		g_hash_table_remove(b->rests, "lit refinery");
		g_hash_table_remove(b->rests, "feeds");
		for (i = 0; i < CRAFT_BRAIN_WORKS; i++)
		{
			g_autofree gchar *lit = g_strdup_printf("lit %u", i);

			g_hash_table_remove(b->rests, lit);
		}
		waits(b, rule);
		return TRUE;
	}
	if (b->works_goes > 90)
	{
		b->works_goes = 0;
		note(b, "no rubber comes out of the chemical plant");
		rest(b, "cracks", 10 * RESTS);
		return FALSE;
	}
	/* (0.122: the refinery stands still once one of its tanks is full, and then
	 * nothing comes to the cracker any more: a few canisters out of that one.
	 * It waited by the plant for plastic for twenty minutes) */
	if (b->works_goes % 10u == 9u && craft_control_count(b->control, "canister") > 0 && !resting(b, "drained"))
	{
		rest(b, "drained", 2 * 60 * G_USEC_PER_SEC);
		g_hash_table_remove(b->rests, "tap");
		g_hash_table_remove(b->rests, "refinery");
		b->can_goes = 0;
		b->drain_until = g_get_monotonic_time() + 45 * G_USEC_PER_SEC;
	}
	if (g_get_monotonic_time() < b->drain_until && craft_control_count(b->control, "canister") > 0 && at_the_refinery(b, rule, "lubricant_canister"))
		return TRUE;
	if (!resting(b, "feeds"))
	{
		rest(b, "feeds", 60 * G_USEC_PER_SEC);
		if (wire_up(b, rule, (b->works_goes % 2u == 0u) ? "pumpjack" : "refinery"))
			return TRUE;
	}
	/* 5. a look into the plant now and then */
	if (!resting(b, "plant look"))
	{
		rest(b, "plant look", 20 * G_USEC_PER_SEC);
		b->planting = TRUE;
		o = json_object_new();
		json_object_set_double_member(o, "x", b->works[5][0]);
		json_object_set_double_member(o, "y", b->works[5][1]);
		json_object_set_double_member(o, "z", b->works[5][2]);
		act(b, rule, NULL, "use", o);
		return TRUE;
	}
	waits_by(b, rule, b->works[5]);
	return TRUE;
}

/*
 * light_up:
 *
 * One act towards @lamp alight (0.100): on level ground, with the generator
 * that stands about taken up and set beside it.  Where the generator stood
 * first there was often no room left for a wire and a lamp in a row.
 *
 * Returns: whether it did one; else it is set down anywhere
 */
static gboolean
light_up(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *lamp
){
	static const gchar *const parts[] = { "combustion_generator", "cable", "coal", NULL };
	static const gint counts[] = { 1, 1, 2 };
	CraftClient *c = b->control->client;
	gint cell[3];

	if (craft_control_nearest(b->control, lamp, 24, TRUE, cell))
	{
		if (wire_up(b, rule, lamp))
			return TRUE;
		/* (coal is in it: a moment.  Else no side of it will do: elsewhere) */
		if (resting(b, "stoke") || resting(b, "take lamp"))
			waits(b, rule);
		else
		{
			JsonObject *o = with_string("block", lamp);

			/* (long enough not to do it over and over; it waited out a minute
			 * and a half beside a lamp in a better place, 0.116) */
			rest(b, "take lamp", RESTS / 4);
			json_object_set_int_member(o, "count", 1);
			json_object_set_double_member(o, "seconds", 20.0);
			act(b, rule, NULL, "dig", o);
		}
		return TRUE;
	}
	if (craft_control_count(b->control, lamp) == 0 || resting(b, "light up"))
		return FALSE;
	if (takes_engine(b, rule) || packs(b, rule, parts, counts))
		return TRUE;
	/* up with it first (0.116): the coal for it was dug for down a mine, the
	 * level ground was the meadow twenty-eight blocks overhead, and it ended up
	 * wiring a lamp in a crack in the rock */
	if ((craft_brain_deep_down(c) || under_ground(c)) && !resting(b, "up with the lamp"))
	{
		if (++b->lamp_climbs <= 6)
		{
			climb(b, rule, NULL);
			return TRUE;
		}
		rest(b, "up with the lamp", RESTS);
	}
	b->lamp_climbs = 0;
	if (!level_site(b, c->pos[0], c->pos[2], cell))
		return FALSE;
	sets_at(b, rule, "light up", lamp, cell);
	return TRUE;
}

/* ── the machines ────────────────────────────────────────────────────── */

enum { WORK_NONE, WORK_LOAD, WORK_RUN, WORK_COLLECT };

static void
work_over(
	CraftBrain *b
){
	b->work_phase = WORK_NONE;
	b->work_dark = FALSE;
	b->work_cold = FALSE;
	g_clear_pointer(&b->work_tool, g_free);
	g_clear_pointer(&b->work, g_free);
	g_clear_pointer(&b->work_out, g_free);
	g_clear_pointer(&b->work_in, g_ptr_array_unref);
}

/*
 * work:
 *
 * Something a workshop machine makes (0.97): the machine set up if none is
 * about, and opened with what it takes in the bag.  What follows is
 * work_window() and work_on(): in with it, power if it says it has none, a
 * wait, and out with what it made.
 *
 * Returns: whether it does something about it
 */
static gboolean
work(
	CraftBrain             *b,
	CraftBrainRule          rule,
	const CraftRecipeEntry *e,
	guint                   runs,
	const gchar            *out
){
	CraftClient *c = b->control->client;
	gint cell[3];
	guint i;

	if (e->station == NULL || lrg_voxel_block_registry_lookup(c->registry, e->station) == LRG_VOXEL_AIR)
		return FALSE;
	if (!craft_control_nearest(b->control, e->station, 32, TRUE, cell))
	{
		if (resting(b, "place machine"))
			return FALSE;
		if (craft_control_count(b->control, e->station) > 0)
		{
			act(b, rule, "place machine", "place", with_string("with", e->station));
			return TRUE;
		}
		return strcmp(e->station, out) != 0 && obtain(b, rule, e->station, 1);
	}
	work_over(b);
	/* (what was tried at the desk says nothing about this one) */
	b->bad_sides = 0;
	g_hash_table_remove(b->rests, "stoke");
	g_hash_table_remove(b->rests, "wire up");
	b->work = g_strdup(e->station);
	b->work_out = g_strdup(out);
	b->work_in = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < e->inputs->len; i++)
	{
		const gchar *name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, i))->name;

		if (name[0] != '#')
			g_ptr_array_add(b->work_in, g_strdup(name));
	}
	b->work_seconds = CLAMP(e->seconds * MAX(runs, 1u), 5.0, 240.0);
	b->work_put = 0;
	b->work_tries = 0;
	b->work_got = FALSE;
	b->work_phase = WORK_LOAD;
	/* (a mould is part of it: it is lent to it, and taken back at the end) */
	if (e->tool != NULL && craft_item_registry_lookup(c->items, e->tool) != CRAFT_ITEM_NONE)
	{
		if (craft_control_count(b->control, e->tool) == 0 && !resting(b, "mould"))
		{
			rest(b, "mould", RESTS);
			work_over(b);
			return obtain(b, rule, e->tool, 1);
		}
		g_ptr_array_add(b->work_in, g_strdup(e->tool));
		b->work_tool = g_strdup(e->tool);
	}
	{
		/* (one that cannot be got at is not tried without end) */
		g_autofree gchar *k = g_strdup_printf("make %s", out);

		act(b, rule, k, "use", with_string("block", e->station));
	}
	return TRUE;
}

/* takes @item out of the open machine, when it has any: the slot of it that is
 * highest on the screen, as the bag is below; FALSE when there is none, or no
 * room for it */
static gboolean
take_out(
	CraftBrain *b,
	guint16     item
){
	CraftClient *c = b->control->client;
	const GArray *slots = craft_input_slots();
	const CraftScreenSlot *top = NULL;
	JsonObject *o;
	gboolean there = FALSE;
	guint i;

	for (i = 0; i < c->container_size && !there; i++)
		there = !craft_item_stack_is_empty(&c->container[i]) && c->container[i].item == item;
	if (!there || resting(b, "take out"))
		return FALSE;
	for (i = 0; slots != NULL && i < slots->len; i++)
	{
		const CraftScreenSlot *s = &g_array_index(slots, CraftScreenSlot, i);

		if (s->item == item && s->box >= 0 && (top == NULL || s->y < top->y))
			top = s;
	}
	if (top == NULL)
		return FALSE;
	/* (no room for it: not for ever) */
	if (++b->work_taken > 4)
	{
		b->work_taken = 0;
		rest(b, "take out", 30 * G_USEC_PER_SEC);
	}
	o = json_object_new();
	json_object_set_double_member(o, "x", top->x + top->size / 2);
	json_object_set_double_member(o, "y", top->y + top->size / 2);
	json_object_set_boolean_member(o, "shift", TRUE);
	act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
	return TRUE;
}

/* the machine's window is open: FALSE when there is nothing more to do in it */
static gboolean
work_window(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	guint16 out = craft_item_registry_lookup(c->items, b->work_out);
	gboolean dark = FALSE;
	gboolean cold = FALSE;
	gboolean making = FALSE;
	gboolean stuck = FALSE;
	GVariantIter it;
	const gchar *key;
	GVariant *v;

	if (c->container_props == NULL)
		return FALSE;
	/* (one that burns something takes coal as well) */
	if (b->work_phase == WORK_LOAD && g_variant_lookup(c->container_props, "bar:fuel", "d", NULL) &&
	    !g_ptr_array_find_with_equal_func(b->work_in, "coal", g_str_equal, NULL))
		g_ptr_array_add(b->work_in, g_strdup("coal"));
	/* in with what it takes, one kind after the other */
	while (b->work_phase == WORK_LOAD && b->work_put < b->work_in->len)
	{
		const gchar *name = g_ptr_array_index(b->work_in, b->work_put++);

		if (craft_control_count(b->control, name) > 0)
		{
			JsonObject *o = with_string("item", name);

			json_object_set_boolean_member(o, "shift", TRUE);
			json_object_set_boolean_member(o, "own", TRUE);
			act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
			return TRUE;
		}
	}
	/* out with what it made */
	if (take_out(b, out))
	{
		b->work_got = TRUE;
		return TRUE;
	}
	b->work_taken = 0;
	g_variant_iter_init(&it, c->container_props);
	while (g_variant_iter_next(&it, "{&sv}", &key, &v))
	{
		dark |= g_str_has_prefix(key, "text:no power");
		cold |= g_str_has_prefix(key, "text:no fuel");
		making |= g_str_has_prefix(key, "text:making");
		stuck |= g_str_has_prefix(key, "text:voltage") || strstr(key, "clean, closed room") != NULL;
		g_variant_unref(v);
	}
	/* (what this one cannot see to: another way, or later) */
	if (stuck || (!making && b->work_phase == WORK_COLLECT) || ++b->work_tries > 10)
	{
		g_autofree gchar *k = g_strdup_printf("make %s", b->work_out);

		/* (its mould comes along: another one was made for every lot) */
		if (b->work_tool != NULL && take_out(b, craft_item_registry_lookup(c->items, b->work_tool)))
			return TRUE;
		/* (nothing made of what went in: not the next lot after it) */
		if (stuck || b->work_tries > 10 || !b->work_got)
		{
			note(b, "%s: it does not work here", b->work);
			rest(b, k, RESTS * 4);
		}
		work_over(b);
		return FALSE;
	}
	b->work_dark = dark;
	b->work_cold = cold;
	b->work_phase = WORK_RUN;
	rest(b, "working", (dark || cold) ? 0 : (gint64)(b->work_seconds * G_USEC_PER_SEC));
	b->work_seconds = 15.0;
	return FALSE;
}

/* a machine is at work for one: power for it, a wait, and then back to it */
static gboolean
work_on(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	JsonObject *o;
	gint cell[3];

	if (b->work_phase == WORK_LOAD)
	{
		/* (its window did not come up) */
		work_over(b);
		return FALSE;
	}
	if (b->work_dark)
	{
		b->work_dark = FALSE;
		if (wire_up(b, rule, b->work))
		{
			/* (until it is wired and fed: that takes several goes) */
			b->work_dark = b->key == NULL || strcmp(b->key, "stoke") != 0;
			if (++b->work_tries > 40)
				work_over(b);
			return TRUE;
		}
		rest(b, "working", 15 * G_USEC_PER_SEC);
	}
	/* nothing to burn in it: coal, and back to put it in */
	if (b->work_cold)
	{
		if (++b->work_tries > 40)
		{
			work_over(b);
			return FALSE;
		}
		if (craft_control_count(b->control, "coal") == 0)
		{
			if (dig_for(b, rule, "firing", "coal", 4) || mine_towards(b, rule, "coal"))
				return TRUE;
			rest(b, "working", 15 * G_USEC_PER_SEC);
		}
		else if (craft_control_nearest(b->control, b->work, 48, TRUE, cell))
		{
			b->work_cold = FALSE;
			b->work_put = 0;
			b->work_phase = WORK_LOAD;
			act(b, rule, NULL, "use", with_string("block", b->work));
			return TRUE;
		}
	}
	if (resting(b, "working"))
	{
		o = json_object_new();
		json_object_set_double_member(o, "seconds", 8.0);
		act(b, rule, NULL, "wait", o);
		return TRUE;
	}
	/* (gone, or far off after a death: let it be) */
	if (!craft_control_nearest(b->control, b->work, 48, TRUE, cell) || ++b->work_tries > 40)
	{
		work_over(b);
		return FALSE;
	}
	b->work_phase = WORK_COLLECT;
	act(b, rule, NULL, "use", with_string("block", b->work));
	return TRUE;
}

/*
 * tends_kiln:
 *
 * The furnace was filled and works by itself (0.105): metal, coal and wood that
 * are to be had near by, then back to it for what it made.
 *
 * Returns: whether it does something about it
 */
static gboolean
tends_kiln(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	static const struct { const gchar *block; const gchar *item; gint most; } near_by[] =
	{
		{ "iron_ore", "raw_iron", 16 }, { "copper_ore", "raw_copper", 16 }, { "coal_ore", "coal", 20 }, { "tin_ore", "raw_tin", 4 },
		{ "oak_log", "oak_log", 16 }, { "birch_log", "birch_log", 8 }, { "spruce_log", "spruce_log", 8 }, { "sand", "sand", 6 }
	};
	CraftClient *c = b->control->client;
	gdouble left = (gdouble)(b->kiln_done - g_get_monotonic_time()) / G_USEC_PER_SEC;
	gdouble away;
	JsonObject *o;
	gint cell[3];
	guint i;

	if (!b->kiln_on)
		return FALSE;
	away = hypot(hypot(b->kiln[0] - c->pos[0], b->kiln[2] - c->pos[2]), b->kiln[1] - c->pos[1]);
	/* (called far away by something else: what is in it is let go) */
	if (away > 120.0 || craft_dimension_at(c->pos[0], c->pos[2]) != craft_dimension_at(b->kiln[0], b->kiln[2]))
	{
		b->fire_on = FALSE;
		b->kiln_on = FALSE;
		return FALSE;
	}
	/* (it is gone: dug up with what was in it, or blown up.  Three times it
	 * waited and asked for it, 0.106) */
	if (away < 24.0 && lrg_voxel_world_get_voxel(c->world, b->kiln[0], b->kiln[1], b->kiln[2]) != lrg_voxel_block_registry_lookup(c->registry, "furnace"))
	{
		next_fire(b);
		return b->kiln_on && tends_kiln(b, rule);
	}
	/* (supper or an enemy took it out of reach: back to it.  Eight ingots stayed
	 * in a furnace forty blocks off, and it dug for as many again, 0.106) */
	if (away > 24.0)
	{
		/* (down to it with wood for the pickaxe that brings it up again: it dug
		 * forty blocks down with the last one, and scratched itself up by hand,
		 * 0.110) */
		if (c->pos[1] - b->kiln[1] > 16.0 && !craft_brain_deep_down(c) && !under_ground(c) && wood_carried(b) < 10 && !resting(b, "wood for the fire"))
		{
			if (dig_for(b, rule, "#logs", "#logs", 4))
				return TRUE;
			rest(b, "wood for the fire", 3 * RESTS);
		}
		/* (nor by hand: with wood and stone for a pickaxe in the bag it scratched
		 * at the rock for two minutes to get to its furnace, 0.118) */
		if (pickaxe_left(c) == 0 && !resting(b, "pickaxe for the fire"))
		{
			if (++b->kiln_kit <= 10 && obtain(b, rule, (stone_carried(b) >= 3) ? "stone_pickaxe" : "wooden_pickaxe", 1))
				return TRUE;
			b->kiln_kit = 0;
			rest(b, "pickaxe for the fire", RESTS);
		}
		if (++b->kiln_back > 3)
		{
			b->fire_on = FALSE;
			b->kiln_on = FALSE;
			return FALSE;
		}
		o = json_object_new();
		json_object_set_double_member(o, "x", b->kiln[0]);
		json_object_set_double_member(o, "y", b->kiln[1]);
		json_object_set_double_member(o, "z", b->kiln[2]);
		json_object_set_double_member(o, "within", 3.0);
		json_object_set_double_member(o, "seconds", 120.0);
		json_object_set_boolean_member(o, "dig", TRUE);
		act(b, rule, NULL, "walk", o);
		return TRUE;
	}
	if (lights_another(b, rule))
		return TRUE;
	if (left > 0.0)
	{
		for (i = 0; i < G_N_ELEMENTS(near_by) && left > 12.0; i++)
		{
			const CraftItemDef *with = tool_for(c, near_by[i].block);
			g_autofree gchar *k = g_strdup_printf("beside the fire %s", near_by[i].block);
			guint16 id = lrg_voxel_block_registry_lookup(c->registry, near_by[i].block);

			if (resting(b, k) || id == LRG_VOXEL_AIR || craft_control_count(b->control, near_by[i].item) >= near_by[i].most ||
			    !craft_material_table_harvests(c->materials, id, with) || !craft_control_nearest(b->control, near_by[i].block, 16, TRUE, cell) ||
			    hypot(hypot(cell[0] - b->kiln[0], cell[2] - b->kiln[2]), cell[1] - b->kiln[1]) > 20.0 ||
			    /* (nor far below it: it went for coal into a cave fourteen blocks
			     * down, and was a quarter of an hour getting back to eight ingots,
			     * 0.118) */
			    b->kiln[1] - cell[1] > 6)
				continue;
			o = with_string("block", near_by[i].block);
			json_object_set_int_member(o, "count", 4);
			if (g_str_has_suffix(near_by[i].block, "_ore"))
				json_object_set_boolean_member(o, "vein", TRUE);
			if (with != NULL)
				json_object_set_string_member(o, "with", with->name);
			json_object_set_double_member(o, "seconds", CLAMP(left, 15.0, 60.0));
			act(b, rule, k, "dig", o);
			return TRUE;
		}
		waits(b, rule);
		return TRUE;
	}
	if (resting(b, "empty the furnace"))
	{
		waits(b, rule);
		return TRUE;
	}
	/* (no open way back to it: one is dug, 0.118) */
	if (b->kiln_shut)
	{
		b->kiln_shut = FALSE;
		o = json_object_new();
		json_object_set_double_member(o, "x", b->kiln[0]);
		json_object_set_double_member(o, "y", b->kiln[1]);
		json_object_set_double_member(o, "z", b->kiln[2]);
		json_object_set_double_member(o, "within", 3.0);
		json_object_set_double_member(o, "seconds", 60.0);
		json_object_set_boolean_member(o, "dig", TRUE);
		act(b, rule, NULL, "walk", o);
		return TRUE;
	}
	o = with_string("item", b->kiln_item);
	json_object_set_string_member(o, "do", "fetch");
	json_object_set_int_member(o, "x", b->kiln[0]);
	json_object_set_int_member(o, "y", b->kiln[1]);
	json_object_set_int_member(o, "z", b->kiln[2]);
	act(b, rule, "empty the furnace", "smelt", o);
	return TRUE;
}

/*
 * study:
 *
 * One act towards researching what the step says: its samples, a desk, and
 * then to the desk with them.
 *
 * Returns: whether there was something to do
 */
static gboolean
study(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *title
){
	CraftClient *c = b->control->client;
	const CraftResearchNode *n = to_study(c, title);
	gboolean fed;
	gboolean lacks = FALSE;
	gdouble away = 0.0;
	gint cell[3];
	guint i;

	if (n == NULL)
		return FALSE;
	/* it is at work, for two minutes and more: what the next steps take is dug
	 * near by meanwhile (0.103: it stood beside it, a quarter of an hour in all).
	 * Not out of sight of the desk, nor out of the night's hole */
	if (resting(b, "studying"))
	{
		JsonObject *o;

		if (rule == CRAFT_BRAIN_RULE_STEP && !c->grid_on && craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD &&
		    hypot(hypot(b->desk[0] - c->pos[0], b->desk[2] - c->pos[2]), b->desk[1] - c->pos[1]) < 24.0 && pickaxe_left(c) >= SPENT &&
		    stocks_up(b, rule, TRUE, FALSE))
			return TRUE;
		o = json_object_new();
		json_object_set_double_member(o, "seconds", 10.0);
		act(b, rule, NULL, "wait", o);
		return TRUE;
	}
	/* the desk has what it wants and stands still for want of power */
	if (b->dark)
	{
		/* (away from it what it takes is gathered where one is, and then it is
		 * back to the desk: it was forgotten once it was out of sight) */
		if (hypot(hypot(b->desk[0] - c->pos[0], b->desk[2] - c->pos[2]), b->desk[1] - c->pos[1]) > 28.0)
		{
			if (b->lacks != NULL && craft_control_count(b->control, b->lacks) == 0 &&
			    obtain(b, rule, b->lacks, (strcmp(b->lacks, "coal") == 0) ? 4 : 1))
				return TRUE;
			if (!resting(b, "to the desk"))
			{
				JsonObject *o = json_object_new();

				/* (with its height: it stood over a desk forty blocks down, and was
				 * there, and there again, for a quarter of an hour, 0.113) */
				json_object_set_double_member(o, "x", b->desk[0]);
				json_object_set_double_member(o, "y", b->desk[1]);
				json_object_set_double_member(o, "z", b->desk[2]);
				json_object_set_double_member(o, "within", 4.0);
				json_object_set_double_member(o, "seconds", 180.0);
				json_object_set_boolean_member(o, "dig", TRUE);
				act(b, rule, "to the desk", "walk", o);
				return TRUE;
			}
		}
		/* (somebody took it away: another one, then) */
		else if (!craft_control_nearest(b->control, "research_desk", 32, FALSE, cell))
			b->dark = FALSE;
		else if (wire_up(b, rule, "research_desk"))
			return TRUE;
	}
	/* with all of it in the bag back to the desk that has its power: only what is
	 * looked into by hand is done at any table on the way (0.115) */
	if (!n->by_hand && !resting(b, "to my desk") && craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD)
	{
		gdouble x;
		gdouble z;

		if (own_at(b, "research_desk", &x, &z) && resting(b, "to the well") && ((b->broken_off > 0 && b->broken_off < 5) || (b->lowered > 0 && b->lowered < 8)))
		{
			b->next = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
			return TRUE;
		}
		if (own_at(b, "research_desk", &x, &z) && hypot(x - c->pos[0], z - c->pos[2]) > 32.0 && hypot(x - c->pos[0], z - c->pos[2]) < OWN_FAR)
		{
			if (walks_to(b, rule, x, z, 6.0))
				return TRUE;
			rest(b, "to my desk", 3 * RESTS);
		}
	}
	/* (what it holds is seen by opening it: before more is gathered for it) */
	/* (not out of the mine for that, where what is missing is dug for: every five
	 * minutes it came up from its shaft to look, 0.114) */
	if (!resting(b, "look at the desk") && craft_control_nearest(b->control, "research_desk", resting(b, "old desk") ? 4 : 48, TRUE, cell) &&
	    !((craft_brain_deep_down(c) || under_ground(c)) && fabs(cell[1] - c->pos[1]) > 10.0))
	{
		rest(b, "look at the desk", 5 * 60 * G_USEC_PER_SEC);
		memcpy(b->desk, cell, sizeof(b->desk));
		b->study = (gint)n->index;
		b->put = 0;
		act(b, rule, NULL, "use", with_string("block", "research_desk"));
		return TRUE;
	}
	/* (whatever is in the way of the power: not the samples a second time) */
	if (b->dark)
		return FALSE;
	/* (what lies in a desk that is gone, or that no way leads to, is lost) */
	fed = b->fed_node == (gint)n->index;
	if (fed)
	{
		away = hypot(hypot(b->fed_desk[0] - c->pos[0], b->fed_desk[2] - c->pos[2]), b->fed_desk[1] - c->pos[1]);
		if (resting(b, "to the desk") || resting(b, "old desk") || (away < 24.0 && !craft_control_nearest(b->control, "research_desk", 32, FALSE, cell)))
		{
			b->fed_node = -1;
			fed = FALSE;
		}
	}
	for (i = 0; i < n->n_samples; i++)
	{
		const gchar *name;
		guint held = sample_held(c, &n->samples[i], &name);
		guint in = (fed && i < G_N_ELEMENTS(b->fed)) ? MIN(b->fed[i], n->samples[i].count) : 0;

		if (held + in >= n->samples[i].count)
			continue;
		lacks = TRUE;
		if (obtain(b, rule, (n->samples[i].any != NULL) ? sample_tag(c, &n->samples[i]) : name,
		           n->samples[i].count - in - (n->samples[i].any != NULL ? held : 0)))
			return TRUE;
	}
	/* (nothing to be done about the one: about the next, 0.113) */
	if (lacks)
		return FALSE;
	/* (the rest goes to where the first part is) */
	if (fed && away > 28.0)
	{
		JsonObject *o = json_object_new();

		json_object_set_double_member(o, "x", b->fed_desk[0]);
		json_object_set_double_member(o, "y", b->fed_desk[1]);
		json_object_set_double_member(o, "z", b->fed_desk[2]);
		json_object_set_double_member(o, "within", 4.0);
		json_object_set_double_member(o, "seconds", 180.0);
		act(b, rule, "to the desk", "walk", o);
		return TRUE;
	}
	if (craft_control_nearest(b->control, "research_desk", resting(b, "old desk") ? 4 : 48, TRUE, cell))
	{
		memcpy(b->desk, cell, sizeof(b->desk));
		b->study = (gint)n->index;
		b->put = 0;
		act(b, rule, "step", "use", with_string("block", "research_desk"));
		return TRUE;
	}
	if (craft_control_count(b->control, "research_desk") > 0)
	{
		sets_down(b, rule, "step", "research_desk");
		return TRUE;
	}
	/* (down there the last wood is for a pickaxe: up to the trees first) */
	if (!c->grid_on && wood_carried(b) < 10 && (craft_brain_deep_down(c) || under_ground(c)) && !resting(b, "surface") &&
	    craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD)
	{
		climb(b, rule, "surface");
		return TRUE;
	}
	return obtain(b, rule, "research_desk", 1);
}

/*
 * studies_below:
 *
 * With the desk and all its samples in the bag a night's hole is as good a
 * place to research in as any (0.103): with sixteen ingots of copper and the
 * desk it sat there until morning.
 *
 * Returns: whether it does something about it
 */
static gboolean
studies_below(
	CraftBrain  *b,
	const gchar *title
){
	CraftClient *c = b->control->client;
	const CraftResearchNode *n;
	gint cell[3];
	guint i;

	if (!g_str_has_prefix(title, "Research ") || c->research == NULL || b->dark || resting(b, "studying") || resting(b, "step"))
		return FALSE;
	n = to_study(c, title);
	if (n == NULL || (craft_control_count(b->control, "research_desk") == 0 && !craft_control_nearest(b->control, "research_desk", 3, TRUE, cell)))
		return FALSE;
	for (i = 0; i < n->n_samples; i++)
	{
		const gchar *name;

		if (sample_held(c, &n->samples[i], &name) < n->samples[i].count)
			return FALSE;
	}
	return study(b, CRAFT_BRAIN_RULE_NIGHT, title);
}

/* whether the open desk is at work, or has all it needs and waits for power */
static gboolean
desk_works(
	CraftClient *c
){
	GVariantIter it;
	const gchar *key;
	GVariant *v;
	gboolean works = FALSE;

	if (c->container_props == NULL)
		return FALSE;
	g_variant_iter_init(&it, c->container_props);
	while (g_variant_iter_next(&it, "{&sv}", &key, &v))
	{
		works |= g_str_has_prefix(key, "text:") && (g_str_has_suffix(key, " %") || g_str_has_suffix(key, ": its samples are in"));
		g_variant_unref(v);
	}
	return works;
}

/* at the open desk: its node chosen, then its samples in; FALSE when it is
 * done there */
static gboolean
at_the_desk(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const CraftResearchNode *n = (c->research != NULL) ? craft_research_table_get(c->research, (guint)b->study) : NULL;
	g_autofree gchar *button = (n != NULL) ? g_strdup_printf(":node:%s", n->id) : NULL;
	gboolean choose = FALSE;
	gboolean dark = FALSE;
	gboolean waits = FALSE;
	gboolean others = FALSE;
	GVariantIter it;
	const gchar *key;
	GVariant *v;

	if (n == NULL || c->container_props == NULL)
		return FALSE;
	g_variant_iter_init(&it, c->container_props);
	while (g_variant_iter_next(&it, "{&sv}", &key, &v))
	{
		choose |= g_str_has_suffix(key, button);
		dark |= g_str_has_prefix(key, "text:no power");
		/* (another's is not fed with these) */
		if (strstr(key, "put in its samples") != NULL)
		{
			if (strstr(key, n->name) != NULL)
				waits = TRUE;
			else
				others = TRUE;
		}
		g_variant_unref(v);
	}
	if (choose)
	{
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", with_string("text", n->name));
		return TRUE;
	}
	/* (it waits for the samples of something else: nothing is spent yet, so it
	 * is let go, and the choice is there again) */
	if (others && !resting(b, "let go"))
	{
		rest(b, "let go", RESTS);
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", with_string("text", "Stop"));
		return TRUE;
	}
	/* (all of them are looked at, not only the first: with the iron in it already
	 * and none left in the bag, the coal beside it never went in, 0.98.1) */
	if (waits)
	{
		const gchar *name;
		JsonObject *o;
		guint wants[G_N_ELEMENTS(b->fed)];
		guint inside[G_N_ELEMENTS(b->fed)];
		guint held[G_N_ELEMENTS(b->fed)];
		guint n_samples = MIN(n->n_samples, G_N_ELEMENTS(b->fed));
		guint next;

		for (next = 0; next < n_samples; next++)
		{
			wants[next] = n->samples[next].count;
			inside[next] = sample_inside(c, &n->samples[next]);
			held[next] = sample_held(c, &n->samples[next], &name);
		}
		next = craft_brain_next_sample(wants, inside, held, n_samples, b->put);
		if (next < n_samples)
		{
			b->leftover |= inside[next] + held[next] > wants[next];
			sample_held(c, &n->samples[next], &name);
			b->put = next + 1;
			o = with_string("item", name);
			json_object_set_boolean_member(o, "shift", TRUE);
			json_object_set_boolean_member(o, "own", TRUE);
			act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
			return TRUE;
		}
	}
	/* what lies in it now, for when not all of it was carried (0.98: it put six
	 * of eight ingots in, and went to mine another eight) */
	b->fed_node = -1;
	if (waits)
	{
		guint i;

		b->fed_node = b->study;
		memcpy(b->fed_desk, b->desk, sizeof(b->fed_desk));
		for (i = 0; i < n->n_samples && i < G_N_ELEMENTS(b->fed); i++)
			b->fed[i] = sample_inside(c, &n->samples[i]);
	}
	/* (what it says of its power, "not connected" or "no power": none) */
	b->dark = dark;
	b->dark_for = (guint)b->study;
	if (dark)
		return FALSE;
	/* (by hand it takes twice what the table says) */
	rest(b, "studying", waits ? 5 * G_USEC_PER_SEC : (gint64)(n->seconds * 2.2 + 5.0) * G_USEC_PER_SEC);
	return FALSE;
}

/*
 * trail_leads:
 *
 * Whether the way it came can be walked back, all of it (0.98).  One it fell
 * or dug itself down is found out before it is on it: it stood fourteen blocks
 * under the grass, walked down again to where it had come from, and there the
 * next mark was over its head.
 */
static gboolean
trail_leads(
	CraftBrain *b
){
	guint i;

	for (i = 3; i + 2 < b->trail->len; i += 3)
	{
		const gdouble *up = &g_array_index(b->trail, gdouble, i - 3);
		const gdouble *down = &g_array_index(b->trail, gdouble, i);

		if (up[1] - down[1] > hypot(up[0] - down[0], up[2] - down[2]) + 1.5)
			return FALSE;
	}
	return b->trail->len >= 3;
}

/*
 * way_up:
 *
 * How many blocks its pickaxes have to break yet to get it out from here: a
 * stair takes about three a step.  Thirty were kept, however deep it was, and
 * from forty blocks down they led a quarter of the way.
 */
static guint
way_up(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	gint x = (gint)floor(c->pos[0]);
	gint z = (gint)floor(c->pos[2]);
	gint top;
	gint bench[3];

	/* (the way it came is walked, not dug) */
	if (trail_leads(b))
		return SPENT;
	/* (with the wood for another, that one does the rest.  A bench beside it is
	 * as good as one in the bag, 0.119: it set its bench down for a furnace, had
	 * too little wood for another one then, packed it up to climb out, had
	 * enough again, and so on for a quarter of an hour) */
	if (wood_carried(b) >= ((craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 5, TRUE, bench)) ? 2u : 6u))
		return SPENT;
	for (top = MIN(c->max_y, (gint)c->pos[1] + 128); top > (gint)c->pos[1] && !blocked(c, x, top, z); top--)
		;
	return SPENT + 3u * (guint)MAX(top - (gint)c->pos[1], 0);
}

/*
 * stranded:
 *
 * Under the ground with its last pickaxe all but worn out (0.97): another is
 * made while there is wood for one, or it is up and nothing else until it is
 * out.  It went on digging until the last was gone, and then a while up by
 * hand, a while along, and down again, until it starved.
 *
 * The same for one that gets hungry down there with nothing to eat: nothing
 * grows in the rock, and the way up takes minutes.
 *
 * Returns: whether there was something to do
 */
static gboolean
stranded(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	gboolean hungry = c->food <= HUNGRY_BELOW && larder(c) == 0;

	if (c->grid_on || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD || (pickaxe_left(c) >= way_up(b) && !hungry) ||
	    resting(b, "stranded") || !(craft_brain_deep_down(c) || under_ground(c)))
	{
		b->strand_tries = 0;
		return FALSE;
	}
	/* (no higher after a few goes: water or the like is over it, another way then) */
	if (b->strand_tries == 0 || c->pos[1] > b->strand_y + 2.0)
	{
		b->strand_y = c->pos[1];
		b->strand_tries = 0;
	}
	if (++b->strand_tries > 12)
	{
		b->strand_tries = 0;
		rest(b, "stranded", RESTS);
		return FALSE;
	}
	climb(b, rule, NULL);
	return TRUE;
}

static void
forget_trail(
	CraftBrain *b
){
	g_array_set_size(b->trail, 0);
	memset(b->trail_goal, 0, sizeof b->trail_goal);
	b->trail_fails = 0;
}

static gboolean
is_a_foe(
	gpointer key,
	gpointer value,
	gpointer user_data
){
	(void)value;
	(void)user_data;
	return g_str_has_prefix(key, "foe ");
}

/* what it knew of where it was: it may be another world than the last */
static void
forget_place(
	CraftBrain *b
){
	b->pool_known = FALSE;
	b->has_cot = FALSE;
	b->kiln_on = FALSE;
	b->fire_on = FALSE;
	b->fire_wants = 0;
	b->fed_node = -1;
	forget_trail(b);
	b->homeward = FALSE;
	b->pit = G_MININT;
	b->hid = FALSE;
	b->hole = G_MININT;
	b->night_since = 0;
	g_array_set_size(b->grounds, 0);
	b->hunts = 0;
	b->health_seen = 0.0;
	b->bitten = 0;
	b->buried = FALSE;
	b->fetch_kit = 0;
	b->fetch_side = 0;
	b->fetch_there = FALSE;
	b->mends = FALSE;
	b->fetches = 0;
	b->deaths = 0;
	/* (creatures there have the same numbers) */
	g_hash_table_foreach_remove(b->rests, is_a_foe, NULL);
}

/*
 * remember:
 *
 * Where it goes under the ground, a mark every few blocks from the last place
 * in the open (0.97).  It dug its own stair out of every mine, beside the one
 * it had come down by, and wore out the last pickaxe on it.
 */
static void
remember(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const gdouble *last = (b->trail->len >= 3) ? &g_array_index(b->trail, gdouble, b->trail->len - 3) : NULL;
	gdouble d = (last != NULL) ? sqrt((last[0] - c->pos[0]) * (last[0] - c->pos[0]) + (last[1] - c->pos[1]) * (last[1] - c->pos[1]) +
	                                  (last[2] - c->pos[2]) * (last[2] - c->pos[2])) : 0.0;
	guint i;

	if (c->dead || c->vehicle != 0 || c->train != 0 || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD || d > 40.0)
	{
		forget_trail(b);
		b->homeward = FALSE;
		return;
	}
	if (!c->on_ground || b->homeward || (last != NULL && d < 5.0))
		return;
	if (!craft_brain_deep_down(c) && !under_ground(c))
		forget_trail(b);
	/* (a way that begins down here leads nowhere.  It walked one from halfway up
	 * back to the seam it began at, twelve blocks further down, and starved
	 * there; and took it for a way out, so that no pickaxe was spared for one) */
	else if (b->trail->len == 0)
		return;
	/* (round in a circle: the way is the short one) */
	for (i = 0; i + 2 < b->trail->len; i += 3)
	{
		const gdouble *p = &g_array_index(b->trail, gdouble, i);

		if (fabs(p[0] - c->pos[0]) < 3.0 && fabs(p[1] - c->pos[1]) < 2.0 && fabs(p[2] - c->pos[2]) < 3.0)
		{
			g_array_set_size(b->trail, i + 3);
			return;
		}
	}
	if (b->trail->len < 3 * 1024)
		g_array_append_vals(b->trail, c->pos, 3);
}

/*
 * goes_back:
 *
 * One leg along the way it came.
 *
 * Returns: %FALSE when there is none, or it leads nowhere any more
 */
static gboolean
goes_back(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	JsonObject *o;
	gdouble *p = NULL;

	if (!trail_leads(b))
		forget_trail(b);
	/* (there already) */
	while (b->trail->len >= 3)
	{
		p = &g_array_index(b->trail, gdouble, b->trail->len - 3);
		if (hypot(p[0] - c->pos[0], p[2] - c->pos[2]) > 2.0 || fabs(p[1] - c->pos[1]) > 1.6)
			break;
		g_array_set_size(b->trail, b->trail->len - 3);
		b->trail_fails = 0;
	}
	if (p != NULL && b->trail->len >= 3 && memcmp(p, b->trail_goal, sizeof b->trail_goal) == 0)
	{
		/* (not reached: the one before it, and after three of them a new stair) */
		if (++b->trail_fails >= 3)
			forget_trail(b);
		else
			g_array_set_size(b->trail, b->trail->len - 3);
	}
	/* (it fell or dug itself down here: nobody walks up that) */
	if (b->trail->len >= 3)
	{
		p = &g_array_index(b->trail, gdouble, b->trail->len - 3);
		if (p[1] - c->pos[1] > hypot(p[0] - c->pos[0], p[2] - c->pos[2]) + 1.5)
			forget_trail(b);
	}
	if (b->trail->len < 3)
	{
		b->homeward = FALSE;
		b->trail_fails = 0;
		return FALSE;
	}
	p = &g_array_index(b->trail, gdouble, b->trail->len - 3);
	memcpy(b->trail_goal, p, sizeof b->trail_goal);
	b->homeward = TRUE;
	o = json_object_new();
	json_object_set_double_member(o, "x", floor(p[0]));
	json_object_set_double_member(o, "y", floor(p[1] + 0.05));
	json_object_set_double_member(o, "z", floor(p[2]));
	json_object_set_double_member(o, "within", 1.2);
	json_object_set_double_member(o, "seconds", 25.0);
	json_object_set_boolean_member(o, "dig", TRUE);
	act(b, rule, NULL, "walk", o);
	return TRUE;
}

/*
 * stays_below:
 *
 * Nobody goes up at night for the next thing on the list (0.109): it climbed
 * for a minute, met a zombie at the top, dug itself in and climbed again, all
 * night long.  With a pickaxe and something in its stomach it gathers down here
 * what the steps to come will ask for, and goes up in the morning.
 *
 * Returns: whether it stays, and has something to do
 */
static gboolean
stays_below(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	guint t = (guint)(c->world_time % 24000u);
	JsonObject *o;
	gboolean busy;

	if (rule != CRAFT_BRAIN_RULE_STEP || b->works_on || c->mode != CRAFT_GAME_MODE_SURVIVAL || c->grid_on || t < 13000u || t >= 22500u ||
	    craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD || !under_way(c) ||
	    /* (what the way up takes is not dug away for a pastime: with its last
	     * pickaxe gone sixty blocks down it scratched itself out by hand, for
	     * eleven minutes, 0.109) */
	    pickaxe_left(c) < way_up(b) ||
	    (c->food <= HUNGRY_BELOW && larder(c) == 0))
		return FALSE;
	/* (what it looks for may itself lead to a climb: not round in a circle) */
	b->works_on = TRUE;
	busy = stocks_up(b, rule, TRUE, TRUE);
	b->works_on = FALSE;
	if (busy)
		return TRUE;
	o = json_object_new();
	json_object_set_double_member(o, "seconds", 5.0);
	act(b, rule, NULL, "wait", o);
	return TRUE;
}

/* up and out: the way it came, or a new one: with a pickaxe, if one can be
 * made of what is carried */
static void
climb(
	CraftBrain     *b,
	CraftBrainRule  rule,
	const gchar    *key
){
	CraftClient *c = b->control->client;
	gint cell[3];

	if (stays_below(b, rule))
		return;
	if ((craft_brain_deep_down(c) || under_ground(c)) && goes_back(b, rule))
		return;
	/* (the planks for a table and the sticks will do as well: it dug itself out
	 * by hand for a day, with all of it in the bag) */
	if (pickaxe_left(c) < SPENT && !resting(b, "pickaxe to climb"))
	{
		/* (one of wood where it has no stone yet: with its first pickaxe worn out
		 * and a bag of planks it scratched itself up by hand, for seven minutes
		 * and into the night, 0.105) */
		gboolean stony = stone_carried(b) >= 3;
		gboolean table = craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 5, TRUE, cell);

		if (wood_carried(b) >= (table ? 0u : 4u) + (craft_control_count(b->control, "stick") >= 2 ? 0u : 2u) + (stony ? 0u : 3u))
		{
			/* (a table to make, one to put down, sticks and the pickaxe: several goes) */
			if (++b->climb_kit > 10)
			{
				b->climb_kit = 0;
				rest(b, "pickaxe to climb", RESTS / 3);
			}
			else
			{
				gboolean made;

				b->climbing = TRUE;
				made = obtain(b, rule, stony ? "stone_pickaxe" : "wooden_pickaxe", 1);
				b->climbing = FALSE;
				if (made)
					return;
			}
		}
	}
	else
		b->climb_kit = 0;
	/* (the bench it was made at comes along: it asked for it again from up there,
	 * twelve blocks over it, 0.105) */
	/* (with a worn-out pickaxe as well, once there is nothing to make the next
	 * of: a little further up there may be, and no wood for a bench, 0.118) */
	if (takes_along(b, rule, TRUE))
		return;
	/* (a stair of its own from here on: the old way is not gone back to, and
	 * this one is no way down.  Its last pickaxe gone halfway up, it walked back
	 * to the bottom, twice, and dug for four minutes each time) */
	forget_trail(b);
	b->homeward = TRUE;
	{
		JsonObject *o = json_object_new();

		/* (by hand not for minutes on end: there may be a place for the bench
		 * a little further up, 0.98) */
		if (pickaxe_left(c) == 0)
			json_object_set_double_member(o, "seconds", 60.0);
		act(b, rule, key, "surface", o);
	}
}

/*
 * sleeps:
 *
 * The bed it carries set down where it is, and into it.  Below the ground as
 * well, when there is nothing to dig there (0.115): it stood in its mine till
 * morning, six minutes and more, with the bed in the bag.
 *
 * Returns: whether there was something to do
 */
static gboolean
sleeps(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	const gchar *bed;

	if (resting(b, "bed") || c->world_time % 24000u < 13000u || c->world_time % 24000u >= 22500u)
		return FALSE;
	bed = bed_near(b, 5);
	if (bed != NULL && !under_roof(c))
	{
		rest(b, "bed", RESTS);
		act(b, rule, "bed", "use", with_string("block", bed));
		return TRUE;
	}
	if (craft_control_count(b->control, "bed") == 0 || resting(b, "place bed"))
		return FALSE;
	act(b, rule, "place bed", "place", with_string("with", "bed"));
	return TRUE;
}

/* somewhere else: on along the way it went, a little to the side */
static void
roam(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	JsonObject *o;
	gdouble a;

	guint sky = lrg_voxel_world_get_light(c->world, (gint)floor(c->pos[0]), (gint)floor(c->pos[1] + 1.0), (gint)floor(c->pos[2])) >> 4;

	/* (what it made lies at its feet, and room is being made: not off without it,
	 * 0.117) */
	if (rule == CRAFT_BRAIN_RULE_ROAM && b->crammed > 0 && b->crammed < 8 && resting(b, "make room"))
	{
		waits(b, rule);
		return;
	}

	/* at night nobody goes up to look round: there is work down here (0.101: out
	 * it came, among the zombies, while the judge was still reading) */
	if (c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->grid_on && c->food > STARVING && c->world_time % 24000u >= 13000u && c->world_time % 24000u < 23000u &&
	    craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD && under_way(c))
	{
		if (stocks_up(b, rule, TRUE, TRUE) || sleeps(b, rule))
			return;
		o = json_object_new();
		json_object_set_double_member(o, "seconds", 5.0);
		act(b, rule, NULL, "wait", o);
		return;
	}
	/* in a hole with no way out of it, a mine or an open pit: a stair up (not
	 * through somebody's house, which is neither) */
	if (resting(b, "roam") && (!resting(b, "surface") ) && (sky == 0 || sky == 15 || under_ground(c) || b->lost > 3))
	{
		climb(b, rule, "surface");
		/* (once: if that is no way out either, another direction is) */
		rest(b, "surface", RESTS / 2);
		return;
	}
	o = json_object_new();
	/* (turned more after a way that led nowhere) */
	b->rolls = b->rolls * 1103515245u + 12345u;
	/* (after food straight on: it went round and round where all the game had
	 * been eaten, for ten minutes, 0.109) */
	b->roam += ((rule == CRAFT_BRAIN_RULE_FIND_FOOD) ? ((b->rolls >> 16) % 17u) - 8.0 : ((b->rolls >> 16) % 61u) - 30.0) +
	           (resting(b, "roam") ? 110.0 : 0.0);
	g_hash_table_remove(b->rests, "roam");
	/* (over land rather than out to sea, as far as one can see it) */
	{
		guint k;

		for (k = 0; k < 9 && at_sea(c, b->roam); k++)
			b->roam += 40.0;
	}
	a = b->roam * G_PI / 180.0;
	json_object_set_double_member(o, "x", floor(c->pos[0] - sin(a) * FAR_ENOUGH));
	json_object_set_double_member(o, "z", floor(c->pos[2] - cos(a) * FAR_ENOUGH));
	json_object_set_double_member(o, "within", 6.0);
	json_object_set_double_member(o, "seconds", 40.0);
	/* (three ways in a row led nowhere: walled in, and no house is dug through
	 * for less) */
	json_object_set_boolean_member(o, "dig", b->lost >= 3);
	act(b, rule, "roam", "walk", o);
}

/* the nearest creature of @kinds; its number, 0 for none */
static guint
nearest_of(
	CraftBrain          *b,
	const gchar * const *kinds,
	gdouble              within,
	gdouble             *away
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	guint best = 0;

	*away = within;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), 2.0 * (e->pos[1] - c->pos[1]));
		guint i;

		for (i = 0; kinds[i] != NULL && d < *away; i++)
			if (g_pattern_match_simple(kinds[i], e->kind))
			{
				g_autofree gchar *key = g_strdup_printf("foe %u", e->id);

				/* (no way led to it a moment ago) */
				if (d >= 2.5 && resting(b, key))
					break;
				best = e->id;
				*away = d;
			}
	}
	return best;
}

/*
 * graze:
 *
 * Remembers where animals are (0.98), and forgets the place once it stands
 * there and sees none.
 */
static void
graze(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	gdouble away;
	guint id;
	const CraftClientEntity *e;
	guint i;

	if (c->dead || craft_dimension_at(c->pos[0], c->pos[2]) != CRAFT_DIMENSION_OVERWORLD)
		return;
	id = nearest_of(b, game, 64.0, &away);
	e = (id != 0) ? g_hash_table_lookup(c->entities, GUINT_TO_POINTER(id)) : NULL;
	for (i = 0; i + 1 < b->grounds->len; i += 2)
	{
		const gdouble *p = &g_array_index(b->grounds, gdouble, i);

		if (e != NULL && hypot(p[0] - e->pos[0], p[1] - e->pos[2]) < GROUND_WIDE)
			return;
		/* (under the ground nothing up there is in sight) */
		if (e == NULL && hypot(p[0] - c->pos[0], p[1] - c->pos[2]) < 16.0 && !craft_brain_deep_down(c) && !under_ground(c))
		{
			g_array_remove_range(b->grounds, i, 2);
			return;
		}
	}
	if (e == NULL)
		return;
	if (b->grounds->len >= 2 * GROUNDS)
		g_array_remove_range(b->grounds, 0, 2);
	{
		gdouble at[2] = { e->pos[0], e->pos[2] };

		g_array_append_vals(b->grounds, at, 2);
	}
}

/*
 * hunt:
 *
 * Nothing to eat and no animal in sight: to where it saw some last, or else on
 * over land it has not seen (0.98).  It took one short walk, dug for ore for a
 * minute, and starved for a day on a mountain, three minutes from the cows.
 */
static void
hunt(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const gdouble *best = NULL;
	gdouble near = 600.0;
	guint i;

	for (i = 0; i + 1 < b->grounds->len; i += 2)
	{
		const gdouble *p = &g_array_index(b->grounds, gdouble, i);
		gdouble d = hypot(p[0] - c->pos[0], p[1] - c->pos[2]);

		/* (it stands there: a dozen walks of no length went to it, 0.98) */
		if (d < near && d > 10.0)
		{
			near = d;
			best = p;
		}
	}
	/* (in earnest it goes on until there is something, though not for ever) */
	if (c->food > STARVING || ++b->hunts > MOST_HUNTS)
	{
		b->hunts = 0;
		rest(b, "food", RESTS / 2);
	}
	if (best != NULL && !resting(b, "ground"))
	{
		JsonObject *o = json_object_new();

		json_object_set_double_member(o, "x", floor(best[0]));
		json_object_set_double_member(o, "z", floor(best[1]));
		json_object_set_double_member(o, "within", 8.0);
		json_object_set_double_member(o, "seconds", CLAMP(20.0 + near / 2.5, 40.0, 150.0));
		act(b, CRAFT_BRAIN_RULE_FIND_FOOD, "ground", "walk", o);
		return;
	}
	roam(b, CRAFT_BRAIN_RULE_FIND_FOOD);
}

/* the nearest enemy one can do something about: whom no way leads to, behind
 * rock, is let be for a minute (0.97: a miner was called back again and again
 * by a zombie in the next cave), unless something bites: a wall keeps that out */
static guint
nearest_foe(
	CraftBrain *b,
	gdouble     within,
	gdouble    *away
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	guint best = 0;

	*away = within;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), 2.0 * (e->pos[1] - c->pos[1]));
		g_autofree gchar *key = NULL;

		if (d >= *away || !craft_control_is_foe(e))
			continue;
		key = g_strdup_printf("foe %u", e->id);
		/* (what bites has found a way, 0.98) */
		if (resting(b, key) && !(d < 6.0 && g_get_monotonic_time() < b->bitten))
			continue;
		best = e->id;
		*away = d;
	}
	return best;
}

/*
 * nearest_gunman:
 *
 * Who of the people that shoot on sight sees it, and it them (0.122): they
 * do it from thirty blocks, long before anything else is an enemy.
 *
 * Returns: their number, 0 for none
 */
static guint
nearest_gunman(
	CraftBrain *b,
	gdouble    *away
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	guint best = 0;

	*away = GUN_SEES;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), e->pos[1] - c->pos[1]);
		g_autofree gchar *key = NULL;

		if (d >= *away || !is_gunman(e) || !craft_control_sees(c, e))
			continue;
		/* (0.123: one it could not hit from the water kept it there, dying of
		 * thirst, for a quarter of an hour; who hits it is another matter) */
		key = g_strdup_printf("foe %u", e->id);
		if (resting(b, key) && g_get_monotonic_time() >= b->hurt_until)
			continue;
		best = e->id;
		*away = d;
	}
	return best;
}

/* whether what somebody holds is a gun */
static gboolean
has_gun(
	CraftClient *c,
	guint        id
){
	const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(id));
	guint16 held = 0;

	return e != NULL && e->extra != NULL && c->combat != NULL && g_variant_lookup(e->extra, "held", "q", &held) &&
	       craft_combat_table_gun(c->combat, held) != NULL;
}

/* whether somebody is about for whom it breaks off what it does: it has a gun
 * too, or is being shot at */
static gboolean
gunman_matters(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const CraftItemDef *with;
	gdouble away;
	guint who = nearest_gunman(b, &away);

	if (who == 0 || !has_gun(c, who))
		return FALSE;
	with = weapon(c);
	return g_get_monotonic_time() < b->hurt_until || (with != NULL && c->combat != NULL && craft_combat_table_gun(c->combat, with->id) != NULL);
}

/*
 * corpse_near:
 *
 * Somebody else who lies about and was not searched yet (0.122): whoever shot
 * at it had a gun and rounds, and it had none left.
 *
 * Returns: their number, 0 for none
 */
static guint
corpse_near(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	gdouble best = 24.0;
	guint found = 0;

	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]), 2.0 * (e->pos[1] - c->pos[1]));
		g_autofree gchar *key = NULL;

		if (d >= best || g_strcmp0(e->kind, "body") != 0)
			continue;
		key = g_strdup_printf("body %u", e->id);
		if (resting(b, key))
			continue;
		best = d;
		found = e->id;
	}
	return found;
}

/*
 * way_out:
 * @to: (out caller-allocates): where to
 *
 * Away from everyone who is close, where one can run: straight away from the
 * nearest was into a tree, or past the other one, and it was bitten to death
 * from eleven of health while it ran (0.106).  Sixteen ways are looked along
 * for as far as one gets without stopping.
 *
 * Returns: whether there is one worth running
 */
static gboolean
way_out(
	CraftClient *c,
	gint        *to
){
	gdouble most = 0.0;
	guint i;

	for (i = 0; i < 16; i++)
	{
		gdouble dx = cos(i * G_PI / 8.0);
		gdouble dz = sin(i * G_PI / 8.0);
		gint y = (gint)floor(c->pos[1] + 0.1);
		gint at[3] = { 0, 0, 0 };
		guint far = 0;
		guint k;
		gdouble score;
		GHashTableIter iter;
		gpointer v;

		for (k = 1; k <= 20; k++)
		{
			gint x = (gint)floor(c->pos[0] + dx * k);
			gint z = (gint)floor(c->pos[2] + dz * k);
			gint down;

			/* a step up, or down as far as one falls unhurt; not into water */
			if (blocked(c, x, y, z))
				y++;
			for (down = 0; down < 3 && !blocked(c, x, y - 1, z); down++)
				y--;
			if (blocked(c, x, y, z) || blocked(c, x, y + 1, z) || !blocked(c, x, y - 1, z) ||
			    lrg_voxel_fluid_at_point(c->world, x + 0.5, y + 0.2, z + 0.5, NULL) != LRG_VOXEL_AIR)
				break;
			far = k;
			at[0] = x;
			at[1] = y;
			at[2] = z;
		}
		score = far;
		g_hash_table_iter_init(&iter, c->entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const CraftClientEntity *e = v;
			gdouble ex = e->pos[0] - c->pos[0];
			gdouble ez = e->pos[2] - c->pos[2];
			gdouble d = MAX(hypot(ex, ez), 0.1);

			/* (past somebody is worse the nearer they stand) */
			if (d < 14.0 && craft_control_is_foe(e))
				score -= MAX(0.0, (ex * dx + ez * dz) / d + 0.2) * (28.0 - 2.0 * d);
			/* (towards a gun is worse from further off) */
			else if (d < GUN_SEES && is_gunman(e))
				score -= MAX(0.0, (ex * dx + ez * dz) / d + 0.2) * 14.0;
		}
		if (far >= 6 && score > most)
		{
			most = score;
			memcpy(to, at, sizeof(at));
		}
	}
	return most > 3.0;
}

/* (cornered, it fights on however badly hurt it is) */
static void
fight(
	CraftBrain     *b,
	CraftBrainRule  rule,
	guint           id,
	const gchar    *key
){
	g_autofree gchar *who = g_strdup_printf("%u", id);
	JsonObject *o = with_string("entity", who);
	const CraftItemDef *with = weapon(b->control->client);

	if (with != NULL)
		json_object_set_string_member(o, "with", with->name);
	json_object_set_double_member(o, "seconds", 25.0);
	if (rule == CRAFT_BRAIN_RULE_FIGHT && !resting(b, "flee"))
		json_object_set_double_member(o, "until_health", craft_brain_flees_at(foes_close(b->control->client)));
	b->foe = id;
	act(b, rule, key, "fight", o);
}

static gboolean
is_fuel(
	const CraftItemDef *def
){
	return g_strcmp0(def->name, "gasoline_canister") == 0 || g_strcmp0(def->name, "ethanol_canister") == 0;
}

typedef struct
{
	CraftClient *c;
	guint        train;
	gdouble      away;
	guint        car;
} Ride;

/* the nearest car that pulls */
static void
nearest_engine(
	guint                    train,
	guint                    car,
	const CraftRollingStock *kind,
	const gdouble           *pos,
	gdouble                  yaw,
	gdouble                  speed,
	gpointer                 user_data
){
	Ride *r = user_data;
	gdouble d = hypot(pos[0] - r->c->pos[0], pos[2] - r->c->pos[2]);

	(void)yaw;
	(void)speed;
	if (kind == NULL || kind->traction == CRAFT_TRACTION_NONE || d >= r->away || d > 200.0)
		return;
	r->away = d;
	r->train = train;
	r->car = car;
}

/*
 * warms_up:
 *
 * Out of the cold and into its train (0.122): the heater is in the car behind
 * the cab, and the way there leads through the cab.  It stays until it is warm.
 *
 * Returns: whether it does something about it
 */
static gboolean
warms_up(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	Ride ride = { c, 0, 250.0, 0 };
	JsonObject *o;

	if (!c->grid_on || (c->needs_flags & 2u) == 0 || c->body_temp >= (b->warming ? 36.6 : 35.2) || resting(b, "warm"))
	{
		b->warming = FALSE;
		return FALSE;
	}
	if (craft_client_rv_indoors(c) && c->train == 0)
	{
		/* (colder in there than outside: the heater is off, or out of fuel) */
		if (!b->warming)
			b->warm_from = c->body_temp;
		else if (c->body_temp < b->warm_from - 0.6)
		{
			b->warming = FALSE;
			rest(b, "warm", 3 * 60 * G_USEC_PER_SEC);
			return FALSE;
		}
		b->warming = TRUE;
		o = json_object_new();
		json_object_set_double_member(o, "seconds", 4.0);
		act(b, CRAFT_BRAIN_RULE_HEAL, NULL, "wait", o);
		return TRUE;
	}
	if (c->train != 0)
	{
		act(b, CRAFT_BRAIN_RULE_HEAL, "warm", "key", with_string("key", "go_inside"));
		return TRUE;
	}
	craft_client_trains_foreach(c, nearest_engine, &ride);
	if (ride.train == 0)
		return FALSE;
	o = json_object_new();
	json_object_set_int_member(o, "train", ride.train);
	json_object_set_int_member(o, "car", ride.car);
	if (weapon(c) != NULL)
		json_object_set_string_member(o, "with", weapon(c)->name);
	act(b, CRAFT_BRAIN_RULE_HEAL, "warm", "use", o);
	return TRUE;
}

/*
 * quenches:
 *
 * Thirsty, and nothing to drink in the bag (0.132): out of a lake or a river,
 * by the hand.  It died of thirst in the hills, with bandages for an hour.
 *
 * Returns: whether it does something about it
 */
static gboolean
quenches(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	const CraftItemDef *with = NULL;
	gint lake[3];
	JsonObject *o;
	guint i;

	if ((c->needs_flags & 1u) == 0 || c->train != 0 || c->vehicle != 0 || c->thirst > (b->quenching ? 15.0 : 7.0) ||
	    carried_one(c, is_drink) != NULL || resting(b, "water"))
	{
		b->quenching = FALSE;
		return FALSE;
	}
	if (!craft_control_nearest(b->control, "water", 64, TRUE, lake))
	{
		b->quenching = FALSE;
		rest(b, "water", 15 * G_USEC_PER_SEC);
		return FALSE;
	}
	b->quenching = TRUE;
	for (i = 0; i < 9 && with == NULL; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (def != NULL && def->kind == CRAFT_ITEM_KIND_TOOL && (c->combat == NULL || craft_combat_table_gun(c->combat, def->id) == NULL))
			with = def;
	}
	o = with_string("block", "water");
	if (with != NULL)
		json_object_set_string_member(o, "with", with->name);
	act(b, CRAFT_BRAIN_RULE_DRINK, "water", "use", o);
	return TRUE;
}

/*
 * cools_down:
 *
 * Too hot (0.131): out of the mine, or away from whatever it is.  It sat still
 * to heal beside magma, and died of it a minute later.
 *
 * Returns: whether it does something about it
 */
static gboolean
cools_down(
	CraftBrain *b
){
	CraftClient *c = b->control->client;

	if (c->body_temp < 39.3)
		b->cooling = 0;
	if ((c->needs_flags & 2u) == 0 || c->body_temp < 39.3 || c->train != 0 || c->vehicle != 0 || resting(b, "cool"))
		return FALSE;
	/* (and if that does not help, what it was at: it is not known what would) */
	if (++b->cooling > 4)
	{
		b->cooling = 0;
		rest(b, "cool", 60 * G_USEC_PER_SEC);
		return FALSE;
	}
	if ((craft_brain_deep_down(c) || under_ground(c)) && b->cooling % 2 == 1)
		climb(b, CRAFT_BRAIN_RULE_FLEE, "surface");
	else
		roam(b, CRAFT_BRAIN_RULE_FLEE);
	return TRUE;
}

/* a vehicle of one's own that stands about: the nearest with one of these names */
static guint
nearest_vehicle(
	CraftClient         *c,
	const gchar * const *names,
	gdouble              within
){
	GHashTableIter iter;
	gpointer v;
	guint best = 0;

	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]);

		if (e->vehicle == NULL || d >= within || !g_strv_contains(names, e->vehicle))
			continue;
		best = e->id;
		within = d;
	}
	return best;
}

/*
 * drives_out:
 *
 * One act towards riding something of one's own (0.121): it builds a
 * motorcycle, the cheapest, sets it down where there is open ground, fills it
 * and gets on.  It had driven trains only, and looked for gasoline for a
 * vehicle it did not have.
 *
 * Returns: whether there was something to do
 */
static gboolean
drives_out(
	CraftBrain         *b,
	CraftBrainRule      rule,
	const CraftItemDef *fuel
){
	static const gchar *const own[] = { "motorcycle", "atv", "truck", NULL };
	CraftClient *c = b->control->client;
	g_autofree gchar *who = NULL;
	guint id = nearest_vehicle(c, own, 64.0);
	JsonObject *o;
	guint i;

	/* in it, and the tank is empty: out, and remember that */
	if (c->vehicle != 0)
	{
		b->empty = c->vehicle;
		b->mounts = 0;
		act(b, rule, NULL, "key", with_string("key", "sneak"));
		return TRUE;
	}
	if (id != 0)
	{
		who = g_strdup_printf("%u", id);
		if (id == b->empty)
		{
			/* (what it holds goes into the tank) */
			if (fuel == NULL)
				return obtain(b, rule, "gasoline_canister", 1);
			b->empty = 0;
			o = with_string("entity", who);
			json_object_set_string_member(o, "with", fuel->name);
			act(b, rule, "step", "use", o);
			return TRUE;
		}
		/* (one sees what is in the tank from the seat.  Four tries, and then it
		 * is left: something is in the way there) */
		if (b->mounts < 4)
		{
			b->mounts++;
			o = with_string("entity", who);
			if (weapon(c) != NULL)
				json_object_set_string_member(o, "with", weapon(c)->name);
			act(b, rule, "step", "use", o);
			return TRUE;
		}
		if (!resting(b, "mounting"))
		{
			rest(b, "mounting", RESTS);
			b->mounts = 0;
		}
		return FALSE;
	}
	for (i = 0; own[i] != NULL; i++)
	{
		guint k;

		if (craft_control_count(b->control, own[i]) == 0)
			continue;
		/* on the ground before it, the way that is open longest */
		if (craft_brain_deep_down(c) || under_ground(c))
		{
			climb(b, rule, "surface");
			return TRUE;
		}
		if (!b->looked_out)
		{
			gdouble best = -1.0;
			gdouble yaw = 0.0;

			for (k = 0; k < 16; k++)
			{
				gdouble free_ = craft_control_open_road(c, c->pos, k * 22.5, 30.0);

				if (free_ > best)
				{
					best = free_;
					yaw = k * 22.5;
				}
			}
			/* (among trees there is no riding: a little further) */
			if (best < 10.0)
				return FALSE;
			b->looked_out = TRUE;
			o = json_object_new();
			json_object_set_double_member(o, "yaw", yaw);
			json_object_set_double_member(o, "pitch", -42.0);
			act(b, rule, NULL, "look", o);
			return TRUE;
		}
		b->looked_out = FALSE;
		if (c->inv[c->selected].item != craft_item_registry_lookup(c->items, own[i]))
		{
			b->looked_out = TRUE;
			act(b, rule, "step", "hold", with_string("item", own[i]));
			return TRUE;
		}
		act(b, rule, "step", "key", with_string("key", "use"));
		return TRUE;
	}
	return obtain(b, rule, "motorcycle", 1);
}

/* a car without an engine within @within of a place: its train, 0 for none */
typedef struct
{
	gdouble x;
	gdouble z;
	gdouble within;
	guint   train;
	gdouble was;      /* before @train was taken for it */
	guint   other;
} Loose;

static void
loose_car(
	guint                    train,
	guint                    car,
	const CraftRollingStock *kind,
	const gdouble           *pos,
	gdouble                  yaw,
	gdouble                  speed,
	gpointer                 user_data
){
	Loose *l = user_data;
	gdouble d = hypot(pos[0] - l->x, pos[2] - l->z);

	(void)yaw;
	(void)speed;
	/* (0.124) what is found stands alone: its own train stood in the siding too,
	 * and a hundred and ninety times it took the wrench to that, which costs the
	 * steel the other one's wheels are mended with */
	if (car == 1 && train == l->train)
	{
		l->train = l->other;
		l->within = l->was;
		return;
	}
	if (kind == NULL || kind->traction != CRAFT_TRACTION_NONE || car != 0 || d >= l->within)
		return;
	l->was = l->within;
	l->other = l->train;
	l->within = d;
	l->train = train;
}

/* whether the last that was said with @with in it came after @without */
static gboolean
said_last(
	CraftBrain  *b,
	const gchar *with,
	const gchar *without
){
	guint i;

	for (i = b->control->said->len; i > 0; i--)
	{
		const gchar *line = g_ptr_array_index(b->control->said, i - 1);

		if (strstr(line, with) != NULL)
			return TRUE;
		if (without != NULL && strstr(line, without) != NULL)
			return FALSE;
	}
	return FALSE;
}

/*
 * brings_car:
 *
 * One act towards the first hidden car (0.122; the `overgrown_siding` of
 * data/worldgen/mainline.yaml), as the guide has it: the train stops before
 * the points, what grows on the siding goes, the car is mended with what lies
 * in the toolbox beside it, the lever is thrown, and the train creeps up.  It
 * drove past, every time, for 13 000 blocks.
 *
 * Returns: whether there was something to do
 */
static gboolean
brings_car(
	CraftBrain     *b,
	CraftBrainRule  rule,
	gdouble         x,
	gdouble         z
){
	CraftClient *c = b->control->client;
	const guint16 ballast = lrg_voxel_block_registry_lookup(c->registry, "ballast");
	Loose loose = { x, z, 3.0, 0, 0.0, 0 };
	Ride ride = { c, 0, G_MAXDOUBLE, 0 };
	JsonObject *o;
	gint mx;
	gint mz;
	gint bed;
	gint i;
	gint k;
	gint h;

	if (resting(b, "siding"))
		return FALSE;
	/* where it is: the marker leads to the stop, and later to the car itself */
	craft_client_trains_foreach(c, loose_car, &loose);
	mx = (gint)floor(x) - (loose.train != 0 ? 70 : 0);
	mz = (gint)floor(z) - (loose.train != 0 ? 10 : 0);
	if (!b->at_siding || ABS(mx - b->siding[0]) > 8)
	{
		b->at_siding = TRUE;
		b->siding[0] = mx;
		b->siding[1] = mz;
		b->car_mended = loose.train != 0;
		b->car_points = FALSE;
		b->car_goes = 0;
	}
	mx = b->siding[0];
	mz = b->siding[1];
	if (b->car_goes > 12)
	{
		note(b, "nothing comes of it at the siding");
		b->car_goes = 0;
		rest(b, "siding", 5 * 60 * G_USEC_PER_SEC);
		return FALSE;
	}

	/* 1. there by train: to before the points, or up to the car */
	if (c->train != 0 && c->train_driving)
	{
		/* (on the main line past the points, which are set already: back before them
		 * first.  It drove up and down beside the car) */
		if (b->car_points && (c->pos[0] < mx - 76.0 || fabs(c->pos[2] - (mz + 10)) < 3.0 || (c->pos[0] < mx - 20.0 && fabs(c->pos[2] - mz) > 1.5)))
		{
			const gboolean near = c->pos[0] > mx + 30.0 && fabs(c->pos[2] - (mz + 10)) < 3.0;

			o = json_object_new();
			b->car_goes++;
			if (near)
			{
				json_object_set_double_member(o, "blocks", 45.0);
				json_object_set_double_member(o, "seconds", 60.0);
			}
			else
			{
				json_object_set_double_member(o, "x", mx + 36.0);
				json_object_set_double_member(o, "z", mz + 10.0);
			}
			json_object_set_double_member(o, "speed", near ? 2.0 : 9.0);
			act(b, rule, NULL, "drive", o);
			return TRUE;
		}
		if (c->pos[0] < mx - 104.0 && c->train_dash[3] > 0.02)
		{
			o = json_object_new();
			json_object_set_double_member(o, "x", mx - 82.0);
			json_object_set_double_member(o, "z", mz);
			json_object_set_double_member(o, "speed", 16.0);
			act(b, rule, "step", "drive", o);
			return TRUE;
		}
		/* (it is past the points already: back before them) */
		if (c->pos[0] > (b->car_mended ? mx - 80.0 : mx + 150.0) && c->pos[0] < mx + 4000.0 && c->train_dash[3] > 0.02)
		{
			const gdouble back = c->pos[0] - (mx - 84.0);

			o = json_object_new();
			json_object_set_double_member(o, "blocks", -back);
			json_object_set_double_member(o, "speed", (back > 250.0) ? 16.0 : 9.0);
			json_object_set_double_member(o, "seconds", 60.0 + back / 10.0);
			b->car_goes++;
			act(b, rule, NULL, "drive", o);
			return TRUE;
		}
		if (c->pos[0] >= mx - 104.0 && c->pos[0] < mx + 200.0)
		{
			act(b, rule, NULL, "key", with_string("key", "sneak"));
			return TRUE;
		}
		return FALSE;
	}
	/* (too far to walk: by train) */
	if (hypot(mx - c->pos[0], mz - c->pos[2]) > 260.0)
		return FALSE;

	/* 2. the bed of the siding, and what grows on it: from the near end on */
	bed = G_MININT;
	for (h = (gint)floor(c->pos[1]) + 8; h > (gint)c->pos[1] - 12 && bed == G_MININT; h--)
		for (i = 30; i < 42 && bed == G_MININT; i += 4)
			if (lrg_voxel_world_get_voxel(c->world, mx + i, h, mz + 10) == ballast)
				bed = h;
	if (bed == G_MININT)
	{
		if (hypot(mx + 30 - c->pos[0], mz + 14 - c->pos[2]) < 8.0)
		{
			rest(b, "siding", 5 * 60 * G_USEC_PER_SEC);
			return FALSE;
		}
		o = json_object_new();
		json_object_set_double_member(o, "x", mx + 30.0);
		json_object_set_double_member(o, "z", mz + 14.0);
		json_object_set_double_member(o, "within", 3.0);
		json_object_set_double_member(o, "seconds", 90.0);
		b->car_goes++;
		act(b, rule, NULL, "walk", o);
		return TRUE;
	}
	if (!b->car_mended && !said_last(b, "The siding is clear", NULL))
	{
		for (i = -2; i <= 30; i++)
			for (k = 7; k <= 13; k++)
				for (h = 1; h <= 6; h++)
				{
					guint16 id = lrg_voxel_world_get_voxel(c->world, mx + i, bed + h, mz + k);
					g_autofree gchar *key = NULL;
					const CraftItemDef *with;

					if (!lrg_voxel_block_registry_is_collidable(c->registry, id))
						continue;
					key = g_strdup_printf("thicket %d %d %d", i, k, h);
					if (resting(b, key))
						continue;
					with = tool_for(c, lrg_voxel_block_registry_get_name(c->registry, id));
					o = json_object_new();
					json_object_set_double_member(o, "x", mx + i);
					json_object_set_double_member(o, "y", bed + h);
					json_object_set_double_member(o, "z", mz + k);
					json_object_set_double_member(o, "seconds", 15.0);
					if (with != NULL)
						json_object_set_string_member(o, "with", with->name);
					rest(b, key, 20 * G_USEC_PER_SEC);
					act(b, rule, NULL, "dig", o);
					return TRUE;
				}
	}

	/* 3. the car: what mends it lies beside it */
	if (!b->car_mended)
	{
		Loose car = { mx + 70.0, mz + 10.0, 12.0, 0, 12.0, 0 };

		if (said_last(b, "is yours. Drive your train up to it", NULL))
		{
			b->car_mended = TRUE;
			b->car_goes = 0;
			b->next = g_get_monotonic_time() + G_USEC_PER_SEC / 4;
			return TRUE;
		}
		/* (the wrench, and what the car said it takes) */
		if (craft_control_count(b->control, "wrench") == 0 || (said_last(b, "a wrench and carry", "mended") && !b->car_boxed))
		{
			if (resting(b, "toolbox"))
			{
				waits(b, rule);
				return TRUE;
			}
			/* (room for it: whatever it can do without) */
			rest(b, "toolbox", 20 * G_USEC_PER_SEC);
			o = json_object_new();
			json_object_set_double_member(o, "x", mx + 66.0);
			json_object_set_double_member(o, "y", bed + 1.0);
			json_object_set_double_member(o, "z", mz + 14.0);
			b->looting = TRUE;
			b->car_boxed = TRUE;
			b->car_goes++;
			act(b, rule, NULL, "use", o);
			return TRUE;
		}
		craft_client_trains_foreach(c, loose_car, &car);
		if (car.train == 0)
		{
			b->car_goes += 4;
			rest(b, "siding", 20 * G_USEC_PER_SEC);
			return FALSE;
		}
		o = json_object_new();
		json_object_set_int_member(o, "train", car.train);
		json_object_set_int_member(o, "car", 0);
		json_object_set_string_member(o, "with", "wrench");
		b->car_boxed = FALSE;
		b->car_goes++;
		act(b, rule, NULL, "use", o);
		return TRUE;
	}

	/* 4. the train is to be before the points for them to be thrown */
	craft_client_trains_foreach(c, nearest_engine, &ride);
	if (!b->car_points)
	{
		if (said_last(b, "Points set for the track that turns off", "Points set straight on"))
		{
			b->car_points = TRUE;
			b->car_goes = 0;
		}
		else
		{
			o = json_object_new();
			json_object_set_double_member(o, "x", mx - 60.0);
			json_object_set_double_member(o, "y", bed + 1.0);
			json_object_set_double_member(o, "z", mz - 4.0);
			b->car_goes++;
			act(b, rule, NULL, "use", o);
			return TRUE;
		}
	}
	if (ride.train == 0)
		return FALSE;
	/* 5. aboard */
	o = json_object_new();
	json_object_set_int_member(o, "train", ride.train);
	json_object_set_int_member(o, "car", ride.car);
	if (weapon(c) != NULL)
		json_object_set_string_member(o, "with", weapon(c)->name);
	b->car_goes++;
	act(b, rule, NULL, "use", o);
	return TRUE;
}

/*
 * leaves_siding:
 *
 * Back out of the siding with the new car, and the points straight on again
 * (0.122): its track ends a hundred blocks further on, and the next train
 * east would turn into it once more.
 *
 * Returns: whether it does something about it
 */
static gboolean
leaves_siding(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	const gint mx = b->siding[0];
	const gint mz = b->siding[1];
	JsonObject *o;
	gint lever[3];

	if (!b->at_siding || !b->car_points || b->car_goes > 12 || hypot(mx - c->pos[0], mz - c->pos[2]) > 260.0)
		return FALSE;
	if (c->train != 0 && c->train_driving)
	{
		/* (all of the train: the cab is in its middle now) */
		if (c->pos[0] > mx - 104.0)
		{
			if (c->train_dash[3] <= 0.02)
				return FALSE;
			b->car_goes++;
			o = json_object_new();
			json_object_set_double_member(o, "blocks", -(c->pos[0] - (mx - 112.0)));
			json_object_set_double_member(o, "speed", 9.0);
			act(b, rule, NULL, "drive", o);
			return TRUE;
		}
		act(b, rule, NULL, "key", with_string("key", "sneak"));
		return TRUE;
	}
	/* (on foot while the train is still in there: into it first) */
	{
		Loose loose = { mx + 70.0, mz + 10.0, 50.0, 0, 0.0, 0 };
		Ride ride = { c, 0, G_MAXDOUBLE, 0 };

		craft_client_trains_foreach(c, nearest_engine, &ride);
		craft_client_trains_foreach(c, loose_car, &loose);
		if (ride.train == 0 || loose.train == ride.train)
			return FALSE;
	}
	if (!craft_control_nearest(b->control, "points_lever", 64, FALSE, lever))
		return FALSE;
	if (said_last(b, "Points set straight on", "Points set for the track that turns off"))
	{
		b->car_points = FALSE;
		b->car_goes = 0;
		return FALSE;
	}
	b->car_goes++;
	o = json_object_new();
	json_object_set_double_member(o, "x", lever[0]);
	json_object_set_double_member(o, "y", lever[1]);
	json_object_set_double_member(o, "z", lever[2]);
	act(b, rule, NULL, "use", o);
	return TRUE;
}

/* the creature of @kinds that is nearest to a place */
static guint
nearest_to(
	CraftClient         *c,
	const gchar * const *kinds,
	gdouble              x,
	gdouble              z,
	gdouble              within,
	gdouble             *away
){
	GHashTableIter iter;
	gpointer v;
	guint best = 0;

	*away = within;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(e->pos[0] - x, e->pos[2] - z);
		guint i;

		for (i = 0; kinds[i] != NULL && d < *away; i++)
			if (g_pattern_match_simple(kinds[i], e->kind))
			{
				best = e->id;
				*away = d;
			}
	}
	return best;
}

/*
 * cook_named:
 *
 * "Put the dirty bottle in a furnace" (0.97): something carried that the step
 * speaks of, two words of its name at least, and that a furnace makes into
 * something else, is made into it.  It opened and shut the furnace until it
 * had died of thirst beside it.
 */
static gboolean
cook_named(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	g_autofree gchar *text = NULL;
	g_auto(GStrv) spoken = NULL;
	guint n = craft_item_registry_get_count(c->items);
	guint pass;
	guint i;

	if (b->read == NULL || c->recipe_index == NULL)
		return FALSE;
	text = g_ascii_strdown(b->read, -1);
	/* (whole words: there is no sand in a thousand) */
	spoken = g_strsplit_set(g_strcanon(text, "abcdefghijklmnopqrstuvwxyz0123456789", ' '), " ", -1);
	/* what is carried first; then what is still to be had, by two words of its name */
	for (pass = 0; pass < 2; pass++)
		for (i = 1; i < n; i++)
		{
			const CraftItemDef *def = craft_item_registry_get(c->items, (guint16)i);
			const gchar *name = (def != NULL) ? def->name : NULL;
			g_auto(GStrv) words = NULL;
			GPtrArray *uses;
			guint said = 0;
			guint k;

			if (name == NULL || (uses = craft_recipe_index_using(c->recipe_index, name)) == NULL ||
			    (pass == 0) != (craft_control_count(b->control, name) > 0))
				continue;
			words = g_strsplit(name, "_", 6);
			for (k = 0; words[k] != NULL; k++)
				said += (strlen(words[k]) > 2 && g_strv_contains((const gchar *const *)spoken, words[k])) ? 1 : 0;
			if (said < (pass == 0 ? MIN(2u, k) : 2u))
				continue;
			for (k = 0; k < uses->len; k++)
			{
				const CraftRecipeEntry *e = g_ptr_array_index(uses, k);
				const gchar *made = (e->kind == CRAFT_RECIPE_KIND_SMELT && e->outputs->len > 0)
				                    ? ((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name : NULL;

				if (made != NULL && obtain(b, rule, made, (guint)craft_control_count(b->control, made) + 1))
					return TRUE;
			}
		}
	return FALSE;
}

/*
 * gate_site:
 *
 * Somewhere level near the player for a portal frame along X: ground under
 * four blocks in a row, room for five in height, and floor before it for
 * the steps one builds the upper half from.
 */
static gboolean
gate_site(
	CraftClient *c,
	gint         site[3]
){
	gint px = (gint)floor(c->pos[0]);
	gint py = (gint)floor(c->pos[1] + 0.01);
	gint pz = (gint)floor(c->pos[2]);
	gint best = G_MAXINT;
	gint dx;
	gint dz;
	gint dy;

	for (dz = -10; dz <= 10; dz++)
		for (dx = -12; dx <= 9; dx++)
			for (dy = 3; dy >= -4; dy--)
			{
				gint away = ABS(dx + 1) + ABS(dz) + 3 * ABS(dy);
				gboolean ok = TRUE;
				gint u;
				gint v;
				gint w;

				/* (not on top of oneself) */
				if (away >= best || (dz >= -1 && dz <= 1 && dx >= -4 && dx <= 1))
					continue;
				for (w = 0; w <= 3 && ok; w++)
					for (u = 0; u < 4 && ok; u++)
					{
						gint x = px + dx + u;
						gint z = pz + dz + w;

						ok = lrg_voxel_block_registry_is_collidable(c->registry, lrg_voxel_world_get_voxel(c->world, x, py + dy - 1, z));
						for (v = 0; v < 5 && ok; v++)
						{
							guint16 id = lrg_voxel_world_get_voxel(c->world, x, py + dy + v, z);

							ok = id == LRG_VOXEL_AIR || craft_blocks_is_replaceable(c->registry, id);
						}
					}
				if (!ok)
					continue;
				best = away;
				site[0] = px + dx;
				site[1] = py + dy;
				site[2] = pz + dz;
			}
	return best != G_MAXINT;
}

/* a frame begun before, or by somebody else: its lowest corner, when three
 * of its blocks stand where they belong */
static gboolean
gate_begun(
	CraftBrain *b,
	gint        site[3]
){
	CraftClient *c = b->control->client;
	guint16 frame = lrg_voxel_block_registry_lookup(c->registry, "portal_frame");
	guint most = 2;
	gint cell[3];
	gint u;
	gint v;

	if (!craft_control_nearest(b->control, "portal_frame", 32, TRUE, cell))
		return FALSE;
	for (v = 0; v < 5; v++)
		for (u = 0; u < 4; u++)
		{
			guint n = 0;
			gint i;
			gint k;

			for (k = 0; k < 5; k++)
				for (i = 0; i < 4; i++)
					n += (i == 0 || i == 3) != (k == 0 || k == 4) &&
					     lrg_voxel_world_get_voxel(c->world, cell[0] - u + i, cell[1] - v + k, cell[2]) == frame;
			if (n <= most)
				continue;
			most = n;
			site[0] = cell[0] - u;
			site[1] = cell[1] - v;
			site[2] = cell[2];
		}
	return most > 2 && memcmp(site, b->gate_theirs, sizeof(b->gate_theirs)) != 0;
}

/* puts on armour that is carried for a part of the body with none on (0.97: it
 * went down into the Deep and into every fight with its armour in the bag) */
static gboolean
dress(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	guint i;
	guint k;

	if (c->combat == NULL || resting(b, "dress"))
		return FALSE;
	for (i = CRAFT_ARMOUR_HEAD; i <= CRAFT_ARMOUR_FEET; i++)
		for (k = 0; craft_item_stack_is_empty(&c->armour[i]) && k < CRAFT_CLIENT_INV_SLOTS; k++)
		{
			const CraftArmourSpec *a = craft_item_stack_is_empty(&c->inv[k]) ? NULL : craft_combat_table_armour(c->combat, c->inv[k].item);
			JsonObject *o;

			if (a == NULL || (guint)a->slot != i)
				continue;
			/* (what does not go on is not tried for ever) */
			if (++b->dressed > 8)
			{
				b->dressed = 0;
				rest(b, "dress", RESTS);
				return FALSE;
			}
			o = with_string("with", craft_item_registry_get(c->items, c->inv[k].item)->name);
			json_object_set_boolean_member(o, "up", TRUE);
			act(b, rule, NULL, "use", o);
			return TRUE;
		}
	b->dressed = 0;
	return FALSE;
}

/*
 * raise_gate:
 *
 * A portal frame stands upright: two blocks below, three on each side, two
 * above, and corners of anything, as nothing can be set into the air.  It
 * was laid out on the ground, one block beside the other (0.97).  From the
 * ground nobody sees the top of a block two high, so three steps go up
 * before it, and the upper half is built from there.
 *
 * Returns: %TRUE when it did something about it; %FALSE when the ring is
 *   whole, or there is nothing to build it of or nowhere to
 */
static gboolean
raise_gate(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	/* across, up, towards the player, whether it is of the frame, and
	 * whether it is built from the steps */
	static const gint order[20][5] = {
		{ 1, 0, 0, 1, 0 }, { 2, 0, 0, 1, 0 }, { 0, 0, 0, 0, 0 }, { 3, 0, 0, 0, 0 },
		{ 0, 1, 0, 1, 0 }, { 0, 2, 0, 1, 0 }, { 3, 1, 0, 1, 0 }, { 3, 2, 0, 1, 0 },
		{ 1, 0, 1, 0, 0 }, { 1, 1, 1, 0, 0 }, { 1, 0, 2, 0, 0 }, { 1, 1, 2, 0, 0 }, { 1, 0, 3, 0, 0 }, { 1, 2, 1, 0, 1 },
		{ 0, 3, 0, 1, 2 }, { 3, 3, 0, 1, 2 }, { 0, 4, 0, 0, 2 }, { 3, 4, 0, 0, 2 }, { 1, 4, 0, 1, 2 }, { 2, 4, 0, 1, 2 }
	};
	static const gchar *const any[] = { "cobblestone", "dirt", "stone", "basalt", "sand", "gravel", "cobbled_basalt", NULL };
	CraftClient *c = b->control->client;
	guint16 frame = lrg_voxel_block_registry_lookup(c->registry, "portal_frame");
	const gchar *filler = NULL;
	guint wants = 0;
	guint i;

	for (i = 0; any[i] != NULL && filler == NULL; i++)
		if (craft_control_count(b->control, any[i]) >= 10)
			filler = any[i];
	for (i = 0; any[i] != NULL && filler == NULL; i++)
		if (b->gate_set && craft_control_count(b->control, any[i]) > 0)
			filler = any[i];
	if (!b->gate_set)
	{
		if (resting(b, "gate site"))
			return FALSE;
		b->gate_lit = 0;
		if (!gate_begun(b, b->gate) && !gate_site(c, b->gate))
		{
			rest(b, "gate site", RESTS / 6);
			return FALSE;
		}
		b->gate_set = TRUE;
		b->gate_tries = 0;
	}
	/* first whether there is enough for what is still open */
	for (i = 0; i < G_N_ELEMENTS(order); i++)
		if (order[i][3] && lrg_voxel_world_get_voxel(c->world, b->gate[0] + order[i][0], b->gate[1] + order[i][1], b->gate[2]) != frame)
			wants++;
	if (wants == 0)
	{
		/* (whole, and more is asked for: that one was somebody else's, and
		 * another is built elsewhere) */
		if (b->target != NULL && strcmp(b->target, "portal_frame") == 0)
		{
			memcpy(b->gate_theirs, b->gate, sizeof(b->gate_theirs));
			b->gate_set = FALSE;
			rest(b, "gate site", RESTS);
		}
		return FALSE;
	}
	/* (out of reach of it, with things to fetch: it is found again) */
	if ((guint)MAX(craft_control_count(b->control, "portal_frame"), 0) < wants)
	{
		b->gate_set = FALSE;
		return obtain(b, rule, "portal_frame", wants);
	}
	if (filler == NULL)
		return obtain(b, rule, "cobblestone", 10);
	for (i = 0; i < G_N_ELEMENTS(order); i++)
	{
		gint cell[3];
		guint16 id;
		JsonObject *o;
		gdouble stand[3];

		cell[0] = b->gate[0] + order[i][0];
		cell[1] = b->gate[1] + order[i][1];
		cell[2] = b->gate[2] + order[i][2];
		id = lrg_voxel_world_get_voxel(c->world, cell[0], cell[1], cell[2]);
		if (order[i][3] ? id == frame : lrg_voxel_block_registry_is_collidable(c->registry, id))
			continue;
		/* (a site that does not work out: another one) */
		if (++b->gate_tries > 50)
		{
			b->gate_set = FALSE;
			rest(b, "gate site", RESTS);
			return FALSE;
		}
		/* up the steps first: onto the second, then onto the third */
		if (order[i][4] > 0)
		{
			stand[0] = b->gate[0] + 1.5;
			stand[1] = b->gate[1] + 1 + order[i][4];
			stand[2] = b->gate[2] + ((order[i][4] == 1) ? 2.5 : 1.5);
			if (hypot(stand[0] - c->pos[0], stand[2] - c->pos[2]) > 0.6 || fabs(stand[1] - c->pos[1]) > 0.3)
			{
				o = json_object_new();
				json_object_set_double_member(o, "x", stand[0]);
				json_object_set_double_member(o, "y", stand[1]);
				json_object_set_double_member(o, "z", stand[2]);
				json_object_set_double_member(o, "within", 0.4);
				json_object_set_double_member(o, "seconds", 20.0);
				act(b, rule, NULL, "walk", o);
				return TRUE;
			}
		}
		o = with_string("with", order[i][3] ? "portal_frame" : filler);
		json_object_set_double_member(o, "x", cell[0]);
		json_object_set_double_member(o, "y", cell[1]);
		json_object_set_double_member(o, "z", cell[2]);
		act(b, rule, NULL, "place", o);
		return TRUE;
	}
	return FALSE;
}

/* every block of the frame's ring stands */
static gboolean
gate_whole(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	guint16 frame = lrg_voxel_block_registry_lookup(c->registry, "portal_frame");
	gint u;
	gint v;

	for (v = 0; v < 5; v++)
		for (u = 0; u < 4; u++)
			if ((u == 0 || u == 3) != (v == 0 || v == 4) &&
			    lrg_voxel_world_get_voxel(c->world, b->gate[0] + u, b->gate[1] + v, b->gate[2]) != frame)
				return FALSE;
	return TRUE;
}

/* through a portal, down into the Deep: one that burns, or the frame that is
 * whole and has to be lit */
static gboolean
go_down(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	CraftClient *c = b->control->client;
	JsonObject *o;
	gint cell[3];

	if (resting(b, "portal"))
		return FALSE;
	if (craft_control_nearest(b->control, "portal", 48, FALSE, cell))
	{
		/* (inside it two seconds pass, then it takes one) */
		if (hypot(cell[0] + 0.5 - c->pos[0], cell[2] + 0.5 - c->pos[2]) < 0.6)
		{
			o = json_object_new();
			json_object_set_double_member(o, "seconds", 4.0);
			act(b, rule, NULL, "wait", o);
			return TRUE;
		}
		o = json_object_new();
		json_object_set_double_member(o, "x", cell[0] + 0.5);
		json_object_set_double_member(o, "z", cell[2] + 0.5);
		json_object_set_double_member(o, "within", 0.4);
		json_object_set_double_member(o, "seconds", 40.0);
		act(b, rule, "portal", "walk", o);
		return TRUE;
	}
	if (craft_control_count(b->control, "portal_igniter") == 0)
		return obtain(b, rule, "portal_igniter", 1);
	if (raise_gate(b, rule))
		return TRUE;
	if (!b->gate_set || !gate_whole(b))
		return FALSE;
	/* (whole and it does not light: something is wrong with it) */
	if (++b->gate_lit > 6)
	{
		b->gate_set = FALSE;
		rest(b, "portal", RESTS);
		rest(b, "gate site", RESTS);
		return FALSE;
	}
	o = with_string("with", "portal_igniter");
	/* (any block of it will do: another each time, one may be behind a tree) */
	json_object_set_double_member(o, "x", b->gate[0] + ((b->gate_tries % 3 == 0) ? 2 : (b->gate_tries % 3 == 1) ? 3 : 0));
	json_object_set_double_member(o, "y", b->gate[1] + ((b->gate_tries % 3 == 0) ? 0 : 1));
	json_object_set_double_member(o, "z", b->gate[2]);
	b->gate_tries++;
	act(b, rule, NULL, "use", o);
	return TRUE;
}

/* whether a text that is known is the one of the step shown: its title and that */
static gboolean
was_read(
	gpointer text,
	gpointer value,
	gpointer read
){
	(void)value;
	return g_str_has_suffix(read, text);
}

/*
 * digs_there:
 *
 * No way led to its own desk or furnace: one is dug to the very place.  After
 * two that came to nothing another desk is quicker.
 *
 * Returns: whether it does something about it
 */
static gboolean
digs_there(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	JsonObject *o;

	if (!b->shut_on)
		return FALSE;
	b->shut_on = FALSE;
	rest(b, "dug there", RESTS / 3);
	if (++b->shut_tries > 2)
	{
		b->shut_tries = 0;
		rest(b, "old desk", 10 * 60 * (gint64)G_USEC_PER_SEC);
		return FALSE;
	}
	/* (it stands over it, up in the open: out first, and there over the ground.
	 * Straight at it there was no digging, and with the desk ten blocks overhead
	 * it went 250 blocks away and made another, 0.106) */
	if (b->shut[1] - b->control->client->pos[1] > 4.0 && pickaxe_left(b->control->client) >= SPENT &&
	    (craft_brain_deep_down(b->control->client) || under_ground(b->control->client)))
	{
		climb(b, rule, NULL);
		return TRUE;
	}
	o = json_object_new();
	json_object_set_double_member(o, "x", b->shut[0]);
	json_object_set_double_member(o, "y", b->shut[1]);
	json_object_set_double_member(o, "z", b->shut[2]);
	json_object_set_double_member(o, "within", 1.6);
	json_object_set_double_member(o, "seconds", 90.0);
	json_object_set_boolean_member(o, "dig", TRUE);
	act(b, rule, "dig to it", "walk", o);
	return TRUE;
}

/*
 * arms_itself:
 *
 * A sword of iron and something to wear, out of what it carries over what the
 * steps take: it went down with twenty-five of raw iron in the bag, a sword of
 * stone and its shirt, and one fight cost it twelve of health (0.105).
 *
 * Returns: whether there was something to do
 */
static gboolean
arms_itself(
	CraftBrain     *b,
	CraftBrainRule  rule
){
	static const struct { const gchar *item; const gchar *of; const gchar *ore; gint takes; gint spares; } arms[] =
	{
		{ "iron_sword", "iron_ingot", "raw_iron", 2, 0 },
		{ "leather_chestplate", "leather", NULL, 8, 0 },
		{ "iron_chestplate", "iron_ingot", "raw_iron", 8, 8 },
		{ "leather_leggings", "leather", NULL, 7, 0 },
		{ "iron_helmet", "iron_ingot", "raw_iron", 5, 8 },
		{ "leather_boots", "leather", NULL, 4, 0 }
	};
	CraftClient *c = b->control->client;
	guint i;

	if (c->grid_on || c->combat == NULL || b->kiln_on || resting(b, "arms") || craft_brain_shut_in(c) ||
	    (craft_control_count(b->control, "iron_pickaxe") == 0 && craft_control_count(b->control, "steel_pickaxe") == 0))
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(arms); i++)
	{
		const CraftItemDef *def = craft_item_registry_get(c->items, craft_item_registry_lookup(c->items, arms[i].item));
		const CraftArmourSpec *worn = (def != NULL) ? craft_combat_table_armour(c->combat, def->id) : NULL;
		gint has = craft_control_count(b->control, arms[i].of) + ((arms[i].ore != NULL) ? craft_control_count(b->control, arms[i].ore) : 0);
		const CraftItemDef *with = weapon(c);
		const CraftResearchNode *n = (c->research != NULL && c->research_done != NULL && def != NULL)
		                             ? craft_research_table_unlocked_by(c->research, def->id) : NULL;

		/* (not known yet: it stood at the bench for it fourteen times, 0.106) */
		if (n != NULL && c->research_done[n->index] == 0)
			continue;
		if (def == NULL || craft_control_count(b->control, arms[i].item) > 0 ||
		    has < arms[i].takes + ((arms[i].ore != NULL) ? MAX(arms[i].spares, ingots_kept(b)) : 0))
			continue;
		/* (what lies ready for the desk goes there first: a chestplate out of the
		 * eight for steel put that off by four minutes, 0.107) */
		if (arms[i].ore != NULL && ingots_kept(b) > 0 && craft_control_count(b->control, arms[i].of) >= ingots_kept(b) &&
		    craft_control_count(b->control, arms[i].of) < ingots_kept(b) + arms[i].takes)
			continue;
		if ((worn != NULL) ? !craft_item_stack_is_empty(&c->armour[worn->slot]) : (with != NULL && with->damage >= def->damage))
			continue;
		if (++b->arm_tries > 8)
		{
			b->arm_tries = 0;
			break;
		}
		if (obtain(b, rule, arms[i].item, 1))
			return TRUE;
	}
	/* (looked at again in a while: this is asked before every step) */
	rest(b, "arms", RESTS / 3);
	return FALSE;
}

/* what is spoken of raw in the step stays raw (0.123): two raw beef for the
 * nitre bed went into the furnace for supper, every time.  How many that is */
#define STAYS_RAW (4)

static gint
stays_raw(
	CraftBrain         *b,
	const CraftItemDef *def
){
	g_autofree gchar *words = g_strdelimit(g_strdup(def->name), "_", ' ');

	return (b->read != NULL && strstr(b->read, words) != NULL) ? STAYS_RAW : 0;
}

/*
 * cooks:
 *
 * Meat goes over the fire before it is eaten (0.108): raw beef feeds three and
 * cooked eight, and with raw meat alone it never came to the eighteen at which
 * wounds heal.  In twenty-seven plays it carried the furnace, the coal and the
 * meat about, hungry and at half its health.
 *
 * @least is how many pieces are worth the stop.
 *
 * Returns: whether it does something about it
 */
static gboolean
cooks(
	CraftBrain     *b,
	CraftBrainRule  rule,
	guint           least
){
	CraftClient *c = b->control->client;
	const CraftItemDef *raw = NULL;
	const CraftItemDef *done;
	JsonObject *o;
	gint cell[3];
	guint n;
	guint i;

	/* (the furnace is full of metal, the hole too small for a fire, or the
	 * smoke stayed just now) */
	if (resting(b, "cook") || b->kiln_on || c->grid_on || c->vehicle != 0 || c->train != 0 || craft_brain_shut_in(c) ||
	    (resting(b, "smelt below") && (craft_brain_deep_down(c) || under_ground(c))))
		return FALSE;
	/* the kind that gains most by it */
	for (i = 0; i < CRAFT_CLIENT_INV_SLOTS; i++)
	{
		const CraftItemDef *def = craft_item_stack_is_empty(&c->inv[i]) ? NULL : craft_item_registry_get(c->items, c->inv[i].item);

		if (craft_item_registry_cooked(c->items, def) != NULL && (raw == NULL || def->food > raw->food) &&
		    craft_control_count(b->control, def->name) - stays_raw(b, def) >= (gint)MAX(least, 1u))
			raw = def;
	}
	done = craft_item_registry_cooked(c->items, raw);
	if (done == NULL || craft_control_count(b->control, "coal") + craft_control_count(b->control, "charcoal") < 1)
		return FALSE;
	if (!craft_control_nearest(b->control, "furnace", 6, TRUE, cell))
	{
		if (resting(b, "place furnace"))
			return FALSE;
		/* (one is made for two pieces and more, at a bench it has, of the rubble
		 * it would throw away; none is walked to) */
		if (craft_control_count(b->control, "furnace") == 0)
			return craft_control_count(b->control, raw->name) >= 2 && craft_control_count(b->control, "cobblestone") >= 8 &&
			       (craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 5, TRUE, cell)) &&
			       !resting(b, "make furnace") && obtain(b, rule, "furnace", 1);
		sets_down(b, rule, "place furnace", "furnace");
		return TRUE;
	}
	n = (guint)(craft_control_count(b->control, raw->name) - stays_raw(b, raw));
	o = with_string("item", done->name);
	json_object_set_int_member(o, "count", CLAMP(n, 1u, 6u));
	act(b, rule, "cook", "smelt", o);
	return TRUE;
}

/* one act for the guide's step */
static void
follow(
	CraftBrain  *b,
	const gchar *progress,
	gboolean     there,
	gdouble      x,
	gdouble      z
){
	CraftClient *c = b->control->client;
	const CraftBrainRule rule = CRAFT_BRAIN_RULE_STEP;
	const gchar *t = b->target;
	const CraftItemDef *def;
	gint cell[3];
	gdouble away;
	guint id;
	const gchar *title = "";

	if (dress(b, rule) || digs_there(b, rule))
		return;
	/* (0.122) the first car along the line */
	if (there && b->read != NULL && strstr(b->read, "siding leaves the line") != NULL && brings_car(b, rule, x, z))
		return;
	/* (its bed goes with it in the morning) */
	if (fetches_bed(b, rule))
		return;
	if (craft_control_count(b->control, "bed") == 0 && bed_near(b, 5) != NULL && takes_along(b, rule, FALSE))
		return;
	/* a bed as soon as there is the wool and the wood: the night is over in a moment then */
	if (c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->grid_on && c->vehicle == 0 && c->train == 0 && !craft_brain_deep_down(c) && !under_ground(c) && makes_bed(b, rule))
		return;
	/* what it hunted, cooked (0.108) */
	if (cooks(b, rule, 2))
		return;
	/* before dark the wood for the night's work: no tree grows where it digs in
	 * (0.101) */
	if (c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->grid_on && c->vehicle == 0 && c->train == 0 && !craft_brain_deep_down(c) && !under_ground(c) &&
	    craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD && c->world_time % 24000u >= 11000u && c->world_time % 24000u < 13000u &&
	    wood_carried(b) < 12 && !resting(b, "wood for the night"))
	{
		rest(b, "wood for the night", 10 * G_USEC_PER_SEC);
		if (dig_for(b, rule, "#logs", "#logs", 4))
			return;
	}
	/* sand where it passes some: the first lamp takes glass, and by then there was
	 * none within twenty minutes of the desk (0.115) */
	if (c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->grid_on && c->vehicle == 0 && c->train == 0 && !craft_brain_deep_down(c) && !under_ground(c) &&
	    craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD && pickaxe_left(c) > 0 && !resting(b, "sand by the way") &&
	    craft_control_count(b->control, "sand") + craft_control_count(b->control, "red_sand") + craft_control_count(b->control, "glass") < 4)
	{
		const gchar *sand = craft_control_nearest(b->control, "sand", 12, TRUE, cell) ? "sand"
		                    : craft_control_nearest(b->control, "red_sand", 12, TRUE, cell) ? "red_sand" : NULL;

		rest(b, "sand by the way", 5 * G_USEC_PER_SEC);
		if (sand != NULL)
		{
			JsonObject *o = with_string("block", sand);

			rest(b, "sand by the way", RESTS);
			json_object_set_int_member(o, "count", 4);
			json_object_set_double_member(o, "seconds", 25.0);
			act(b, rule, NULL, "dig", o);
			return;
		}
	}
	/* a sword, as soon as it stands at a bench with the stone for one: it went
	 * for every zombie with its pickaxe, and three of four deaths were that */
	if (!c->grid_on && !resting(b, "sword") && craft_control_count(b->control, "stick") >= 1 && craft_control_count(b->control, "cobblestone") >= 2 &&
	    craft_control_nearest(b->control, "crafting_table", 5, TRUE, cell))
	{
		const CraftItemDef *sword = craft_item_registry_get(c->items, craft_item_registry_lookup(c->items, "stone_sword"));
		const CraftItemDef *has = weapon(c);

		rest(b, "sword", RESTS / 3);
		if (sword != NULL && (has == NULL || has->damage < sword->damage) && obtain(b, rule, "stone_sword", 1))
			return;
	}
	/* and a pickaxe of iron out of the first three ingots: it lasts twice as long
	 * and is quicker, and what comes next takes hours of digging */
	/* (out of those over what the step wants: with the desk's eight in the bag it
	 * made a pickaxe, three times, and was an hour finding more, 0.98) */
	if (!c->grid_on && !resting(b, "iron pickaxe") && craft_control_count(b->control, "iron_ingot") >= 3 + ingots_kept(b) &&
	    craft_control_count(b->control, "iron_pickaxe") == 0 && craft_control_count(b->control, "steel_pickaxe") == 0 &&
	    craft_control_count(b->control, "bronze_pickaxe") == 0 && craft_control_count(b->control, "stick") + (gint)wood_carried(b) >= 2 &&
	    (wood_carried(b) >= 6 || craft_control_count(b->control, "crafting_table") > 0 || craft_control_nearest(b->control, "crafting_table", 5, TRUE, cell)))
	{
		if (++b->pick_tries > 5)
		{
			b->pick_tries = 0;
			rest(b, "iron pickaxe", 5 * 60 * G_USEC_PER_SEC);
		}
		else if (obtain(b, rule, "iron_pickaxe", 1))
			return;
		else
			rest(b, "iron pickaxe", RESTS);
	}
	else if (craft_control_count(b->control, "iron_pickaxe") > 0)
		b->pick_tries = 0;
	if (arms_itself(b, rule))
		return;
	/* (what is in the fire counts as missing: before anything is looked for) */
	if (tends_kiln(b, rule))
		return;
	/* what a machine makes is waited for, and fetched out of it */
	if (b->work_phase != WORK_NONE && work_on(b, rule))
		return;
	/* what the desk had too much of is wanted for the next thing: a portal stood
	 * for want of the obsidian that lay in it */
	/* (what is known needs no power any more: the desk was still held to be dark
	 * long after, as nobody asked it again) */
	if (b->dark && c->research_done != NULL && c->research != NULL &&
	    b->dark_for < craft_research_table_get_count(c->research) && c->research_done[b->dark_for] != 0)
		b->dark = FALSE;
	if (b->leftover && !b->dark && !resting(b, "studying") && craft_control_nearest(b->control, "research_desk", 48, TRUE, cell))
	{
		b->leftover = FALSE;
		b->emptying = TRUE;
		b->taken = 0;
		act(b, rule, NULL, "use", with_string("block", "research_desk"));
		return;
	}
	/* a portal frame has a shape; and what is had only in the Deep is had by
	 * going there, once a frame can be made */
	if (craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD && b->read != NULL)
	{
		if (t != NULL && strcmp(t, "portal_frame") == 0)
		{
			if (raise_gate(b, rule))
				return;
			/* (no level ground here: on, not one beside the other) */
			roam(b, CRAFT_BRAIN_RULE_ROAM);
			return;
		}
		if (strstr(b->read, "portal igniter") != NULL && go_down(b, rule))
			return;
	}
	/* a step about research is the desk's, whatever verb it was read as */
	if (c->guide != NULL)
		g_variant_get_child(c->guide, 1, "&s", &title);
	if (g_str_has_prefix(title, "Research ") && c->research != NULL)
	{
		if (study(b, rule, title))
			return;
		/* (nothing to be had here: elsewhere) */
		rest(b, "step", RESTS / 9);
		roam(b, CRAFT_BRAIN_RULE_ROAM);
		return;
	}
	/* a place is shown only by a step that is about getting there, or about
	 * somebody who is there (0.97): "go shopping" was read as a search, and it
	 * emptied the cupboards of a whole town */
	if (there && c->train == 0 && c->vehicle == 0)
	{
		static const gchar *const people[] = { "human", "trader_*", NULL };
		gdouble far = 0.0;
		guint who = 0;

		/* (the one at the marker, not a customer who stands nearer) */
		if (hypot(x - c->pos[0], z - c->pos[2]) < 8.0)
			who = nearest_to(c, people, x, z, 6.0, &far);

		if (who != 0 && !resting(b, "meet"))
		{
			g_autofree gchar *id = g_strdup_printf("%u", who);
			JsonObject *o = with_string("entity", id);

			json_object_set_boolean_member(o, "sneak", b->read != NULL && strstr(b->read, "to talk") != NULL);
			rest(b, "meet", 6 * G_USEC_PER_SEC);
			act(b, rule, "step", "use", o);
			return;
		}
	}
	/* what has to run and not only stand there (0.100) */
	if (t != NULL && b->read != NULL && !c->grid_on)
	{
		if (strcmp(t, "pumpjack") == 0 && strstr(b->read, "ump oil") != NULL)
		{
			drill(b, rule, there, x, z);
			return;
		}
		/* (or as making the cracker, or the rubber itself: all of it is one work) */
		if ((strstr(b->read, "Crack heavy oil") != NULL || strstr(b->read, "Make rubber") != NULL) && cracks_oil(b, rule, "rubber"))
			return;
		/* (no second cracker set down anywhere: it is of no use there) */
		if ((strstr(b->read, "Crack heavy oil") != NULL || strstr(b->read, "Make rubber") != NULL) && !c->grid_on && resting(b, "cracks"))
		{
			rest(b, "step", RESTS / 3);
			roam(b, CRAFT_BRAIN_RULE_ROAM);
			return;
		}
		if (pipe_up(b, rule, strstr(b->read, "Run a refinery") != NULL ? "refinery" : strcmp(t, "tank") == 0 ? "tank" : NULL))
			return;
		/* (set down or used, as it was read: it has to be alight.  Read as "use"
		 * it clicked on a dark lamp and then laid panes of glass, 0.109) */
		if (strstr(t, "_lamp") != NULL &&
		    (b->step == CRAFT_BRAIN_STEP_PLACE || b->step == CRAFT_BRAIN_STEP_USE ||
		     /* (or as "craft": with two of them made it set them down where it
		      * stood, 200 blocks from its generator, and looked for more, 0.110) */
		     (b->step == CRAFT_BRAIN_STEP_CRAFT && strstr(b->read, "Light ") != NULL &&
		      (craft_control_count(b->control, t) > 0 || craft_control_nearest(b->control, t, 24, TRUE, cell)))) &&
		    light_up(b, rule, t))
			return;
	}
	/* (a step that speaks of pumps wants what is in them) */
	if (b->read != NULL && strstr(b->read, "pump") != NULL && strstr(b->read, "canister") != NULL && at_the_pump(b, rule))
		return;
	/* (to the siding by train, not on foot) */
	switch ((there && hypot(x - c->pos[0], z - c->pos[2]) > 6.0 && !(b->step == CRAFT_BRAIN_STEP_DRIVE && b->read != NULL && strstr(b->read, "siding leaves the line") != NULL))
	        ? CRAFT_BRAIN_STEP_GO : b->step)
	{
	case CRAFT_BRAIN_STEP_GATHER:
	case CRAFT_BRAIN_STEP_CRAFT:
		/* it has been made, and the step still waits: it is to be set down */
		if (b->step == CRAFT_BRAIN_STEP_CRAFT && t != NULL && craft_control_count(b->control, t) > 0 && !resting(b, "set down"))
		{
			guint16 have = craft_item_registry_lookup(c->items, t);
			const CraftItemDef *made = (have != 0) ? craft_item_registry_get(c->items, have) : NULL;

			/* (made and set down three times over: it is not what is wanted) */
			if (made != NULL && made->kind == CRAFT_ITEM_KIND_BLOCK && whole(progress) <= 3 && b->uses >= 3 && b->read != NULL)
			{
				note(b, "%s is not what this step wants", t);
				g_hash_table_add(b->wrong, g_strdup(t));
				g_free(b->wrong_for);
				b->wrong_for = g_strdup(b->read);
				b->uses = 0;
				g_hash_table_foreach_remove(b->known, was_read, b->read);
				g_clear_pointer(&b->read, g_free);
				return;
			}
			if (made != NULL && made->kind == CRAFT_ITEM_KIND_BLOCK)
			{
				b->uses++;
				b->counted = TRUE;
				rest(b, "set down", 60 * G_USEC_PER_SEC);
				act(b, rule, NULL, "place", with_string("with", t));
				return;
			}
		}
		/* it has enough of it, and the step still waits: it is what is smelted of
		 * it that is wanted ("Smelt iron" names the raw kind as well) */
		if (t != NULL && t[0] != '#' && b->read != NULL && (strstr(b->read, "urnace") != NULL || strstr(b->read, "melt") != NULL) &&
		    !g_str_has_suffix(t, "_ingot") && craft_control_count(b->control, t) >= (gint)whole(progress))
		{
			GPtrArray *uses = (c->recipe_index != NULL) ? craft_recipe_index_using(c->recipe_index, t) : NULL;
			guint u;

			for (u = 0; uses != NULL && u < uses->len; u++)
			{
				const CraftRecipeEntry *e = g_ptr_array_index(uses, u);

				if (e->kind == CRAFT_RECIPE_KIND_SMELT && e->outputs->len > 0 &&
				    obtain(b, rule, ((CraftRecipePart *)g_ptr_array_index(e->outputs, 0))->name, missing(progress)))
					return;
			}
		}
		/* ("Mine stone" is the rock there, not what a furnace makes of its rubble) */
		if (b->step == CRAFT_BRAIN_STEP_GATHER && t != NULL && t[0] != '#' && b->read != NULL && strstr(b->read, "melt") == NULL &&
		    strstr(b->read, "urnace") == NULL && of_the_ground(t) && dig_for(b, rule, "step", t, missing(progress)))
			return;
		if (t != NULL && obtain(b, rule, t, (b->step == CRAFT_BRAIN_STEP_CRAFT ? craft_control_count(b->control, t[0] == '#' ? "" : t) : 0) + missing(progress)))
			return;
		if (box_near(b, cell))
		{
			loot(b, rule, cell);
			return;
		}
		break;
	case CRAFT_BRAIN_STEP_PLACE:
		/* (any of several will do, 0.130) */
		if (t == NULL && sets_one_of(b, rule))
			return;
		/* (several of what is no block are had, not put down: "bring home ember
		 * crystals" was read as something to use) */
		if (t != NULL && t[0] != '#' && whole(progress) > 1 && lrg_voxel_block_registry_lookup(c->registry, t) == LRG_VOXEL_AIR)
		{
			if (obtain(b, rule, t, missing(progress)))
				return;
			break;
		}
		/* it stands there already, and the step still waits: it is to be used */
		if (t != NULL && !resting(b, "used") && craft_control_nearest(b->control, t, 6, TRUE, cell))
		{
			rest(b, "used", 20 * G_USEC_PER_SEC);
			act(b, rule, NULL, "use", with_string("block", t));
			return;
		}
		/* (three stand there and one was asked for: it means something else, and
		 * a ninth rack does not help) */
		if (t != NULL && whole(progress) <= 1 && b->uses >= 3)
		{
			rest(b, "step", RESTS);
			break;
		}
		if (t != NULL && craft_control_count(b->control, t) > 0)
		{
			b->uses++;
			act(b, rule, "step", "place", with_string("with", t));
			return;
		}
		if (t != NULL && obtain(b, rule, t, missing(progress)))
			return;
		break;
	case CRAFT_BRAIN_STEP_USE:
		if (t != NULL && t[0] != '#' && whole(progress) > 1 && lrg_voxel_block_registry_lookup(c->registry, t) == LRG_VOXEL_AIR)
		{
			if (obtain(b, rule, t, missing(progress)))
				return;
			break;
		}
		/* (a furnace is not used by looking into it: what the step names goes in) */
		if ((t == NULL || strstr(t, "furnace") != NULL) && b->read != NULL && strstr(b->read, "furnace") != NULL && cook_named(b, rule))
			return;
		/* used again and again, and the step still waits: it is about the other
		 * thing it speaks of ("join workstation and computer": a cable) */
		if (t != NULL && b->uses >= 3 && b->read != NULL)
		{
			g_auto(GStrv) names = all_names(c);
			g_autoptr(GPtrArray) said = craft_brain_named_in(b->read, (const gchar * const *)names, MOST_NAMES);
			const gchar *title_end = strstr(b->read, ". ");
			g_autofree gchar *head = g_strndup(b->read, (title_end != NULL) ? (gsize)(title_end - b->read) : 0);
			g_autofree gchar *words = plain_words(head);
			guint i;

			for (i = 0; i < said->len; i++)
			{
				const gchar *name = g_ptr_array_index(said, i);
				g_autofree gchar *plain = plain_words(name);

				if (strcmp(name, t) == 0 || strstr(words, plain) != NULL || lrg_voxel_block_registry_lookup(c->registry, name) == LRG_VOXEL_AIR)
					continue;
				/* (not one after the other either) */
				if (b->uses >= 6)
				{
					rest(b, "step", RESTS);
					return;
				}
				if (craft_control_count(b->control, name) > 0)
				{
					b->uses++;
					act(b, rule, "step", "place", with_string("with", name));
					return;
				}
				if (obtain(b, rule, name, 1))
					return;
			}
		}
		if (t != NULL && craft_control_nearest(b->control, t, 40, TRUE, cell))
		{
			b->uses++;
			act(b, rule, "step", "use", with_string("block", t));
			return;
		}
		if (t != NULL && craft_control_count(b->control, t) > 0)
		{
			act(b, rule, "step", "place", with_string("with", t));
			return;
		}
		if (t != NULL && obtain(b, rule, t, 1))
			return;
		break;
	case CRAFT_BRAIN_STEP_SEARCH:
		/* (what is aboard first: the coat in the cabinet.  It went out into the
		 * snow without, and froze, 0.121) */
		if (!b->aboard && c->grid_on)
		{
			guint rv = 0;

			if (craft_client_rv_find(c, "camper_cabinet", 16.0, &rv, cell))
			{
				b->aboard = TRUE;
				b->looting = TRUE;
				act(b, rule, NULL, "use", with_string("block", "camper_cabinet"));
				return;
			}
		}
		if (box_near(b, cell))
		{
			loot(b, rule, cell);
			return;
		}
		break;
	case CRAFT_BRAIN_STEP_CONSUME:
		/* (nobody can on a full stomach: later) */
		def = ((c->needs_flags & 1u) != 0 && c->thirst < 19.4) ? carried_one(c, is_drink) : NULL;
		def = (def == NULL && c->food < 19.5) ? carried_one(c, is_meal) : def;
		if (def == NULL && carried_one(c, is_drink) != NULL)
		{
			rest(b, "step", 30 * G_USEC_PER_SEC);
			break;
		}
		if (def != NULL)
		{
			take_in(b, rule, "step", def);
			return;
		}
		if ((id = nearest_of(b, game, 40.0, &away)) != 0)
		{
			fight(b, rule, id, "step");
			return;
		}
		break;
	case CRAFT_BRAIN_STEP_FIGHT:
		if ((id = nearest_of(b, craft_control_foes, 48.0, &away)) != 0)
		{
			fight(b, rule, id, "step");
			return;
		}
		break;
	case CRAFT_BRAIN_STEP_STOW:
	{
		guint i;

		/* done a moment ago, and the step still waits: it means something else */
		if (resting(b, "stowed"))
		{
			if (box_near(b, cell))
			{
				loot(b, rule, cell);
				return;
			}
			if (!resting(b, "make wooden_pickaxe") && obtain(b, rule, "wooden_pickaxe", 1))
				return;
			break;
		}
		rest(b, "stowed", RESTS * 4);
		/* what the step names, else medicine, else anything small */
		def = carried_one(c, is_medicine);
		for (i = 4; def == NULL && i < CRAFT_CLIENT_INV_SLOTS; i++)
			if (!craft_item_stack_is_empty(&c->inv[i]))
				def = craft_item_registry_get(c->items, c->inv[i].item);
		if (def != NULL)
		{
			act(b, rule, "step", "stow", with_string("item", (t != NULL && craft_control_count(b->control, t) > 0) ? t : def->name));
			return;
		}
		break;
	}
	case CRAFT_BRAIN_STEP_DRIVE:
	{
		Ride ride = { c, 0, G_MAXDOUBLE, 0 };
		const CraftItemDef *fuel = carried_one(c, is_fuel);
		JsonObject *o;

		if (leaves_siding(b, rule))
			return;
		/* at the controls: on, a good way */
		if ((c->train != 0 && c->train_driving && c->train_dash[3] > 0.02) || (c->vehicle != 0 && c->driving && c->vfuel > 0.0))
		{
			o = json_object_new();
			json_object_set_double_member(o, "blocks", 350.0);
			/* (off the road a motorcycle throws its rider at full speed) */
			json_object_set_double_member(o, "speed", (c->train != 0) ? 16.0 : 8.0);
			b->mounts = 0;
			act(b, rule, "step", "drive", o);
			return;
		}
		craft_client_trains_foreach(c, nearest_engine, &ride);
		/* (into one with an empty tank only with something for it) */
		if (ride.train != 0 && ride.train == b->dry && fuel != NULL)
			b->dry = 0;
		if (ride.train != 0 && c->train == 0 && ride.train != b->dry)
		{
			o = json_object_new();
			json_object_set_int_member(o, "train", ride.train);
			json_object_set_int_member(o, "car", ride.car);
			/* what it holds goes into the tank; then in, with nothing that would */
			if (fuel != NULL && !resting(b, "fuel"))
			{
				rest(b, "fuel", 60 * G_USEC_PER_SEC);
				json_object_set_string_member(o, "with", fuel->name);
			}
			else if (weapon(c) != NULL)
				json_object_set_string_member(o, "with", weapon(c)->name);
			act(b, rule, "step", "use", o);
			return;
		}
		/* (0.121) no train about: something of its own */
		if (ride.train == 0 && !c->grid_on && drives_out(b, rule, fuel))
			return;
		if (fuel == NULL && obtain(b, rule, "gasoline_canister", 1))
			return;
		break;
	}
	case CRAFT_BRAIN_STEP_WAIT:
	{
		guint hour = (guint)(c->world_time % 24000u);
		JsonObject *o;

		/* (down in a mine it digs for what comes next while it waits) */
		if (under_way(c) && !c->grid_on && stocks_up(b, rule, TRUE, TRUE))
			return;
		/* (and with all of that, or no way on, it sleeps down there: it waited
		 * ten minutes for the morning with a bed in its bag, 0.101) */
		if (!c->grid_on && c->train == 0 && c->vehicle == 0 && hour >= 13000u && hour < 22500u && !resting(b, "bed"))
		{
			const gchar *bed = bed_near(b, 5);

			if (bed != NULL)
			{
				rest(b, "bed", RESTS);
				act(b, rule, "bed", "use", with_string("block", bed));
				return;
			}
			if (craft_control_count(b->control, "bed") > 0 && !resting(b, "place bed"))
			{
				act(b, rule, "place bed", "place", with_string("with", "bed"));
				return;
			}
		}
		/* (by day: a bed, if there is the wool, and wood for what comes) */
		if (!craft_brain_deep_down(c) && !c->grid_on && c->train == 0 && c->vehicle == 0 && c->world_time % 24000u < 13000u)
		{
			if (makes_bed(b, rule))
				return;
			if (wood_carried(b) < 24 && !resting(b, "wood while waiting"))
			{
				rest(b, "wood while waiting", 5 * G_USEC_PER_SEC);
				if (dig_for(b, rule, "#logs", "#logs", 4))
					return;
			}
		}
		o = json_object_new();

		json_object_set_double_member(o, "seconds", 15.0);
		act(b, rule, NULL, "wait", o);
		return;
	}
	default:
		break;
	}
	/* (what its works lack is not to be had beside them: metal and coal out of
	 * other ground, wherever it has got to by now, and then back to them.  It
	 * left the lakes and only walked about, 0.120) */
	if (resting(b, "spoilt ground") && !on_spoilt_ground(b))
	{
		if (stocks_up(b, rule, TRUE, TRUE))
			return;
		if (craft_control_count(b->control, "coal") >= 16)
			rest(b, "spoilt ground", 0);
	}
	/* the guide knows the way */
	/* (not back to where no way leads down to what it lacks) */
	if (there && hypot(x - c->pos[0], z - c->pos[2]) > 6.0 &&
	    !(resting(b, "spoilt ground") && hypot(x - b->spoilt[0], z - b->spoilt[1]) < SPOILT_REACH))
	{
		JsonObject *o = json_object_new();
		const gdouble from[2] = { c->pos[0], c->pos[2] };
		const gdouble to[2] = { x, z };
		gdouble next[2] = { x, z };
		const gboolean far = hypot(x - c->pos[0], z - c->pos[2]) > 60.0;
		gboolean round = far && craft_brain_way_on(&b->way, from, to, next);

		json_object_set_double_member(o, "x", next[0]);
		json_object_set_double_member(o, "z", next[1]);
		json_object_set_double_member(o, "within", round ? 8.0 : 5.0);
		if (round)
			json_object_set_double_member(o, "seconds", 40.0);
		/* (a long way that is shut is not given up for a while: round it) */
		act(b, rule, far ? NULL : "step", "walk", o);
		return;
	}
	/* (nobody walks off from the wheel without getting up) */
	if (c->train != 0 || c->vehicle != 0)
	{
		act(b, rule, NULL, "key", with_string("key", "sneak"));
		return;
	}
	rest(b, "step", RESTS / 3);
	roam(b, CRAFT_BRAIN_RULE_ROAM);
}

/* on a long way it does not turn round for one that is not at its heels; hurt,
 * or with several after it, it does while it still can */
static gboolean
walks_past(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	GHashTableIter iter;
	gpointer v;
	guint near = 0;

	if (!b->far_to_go || c->health <= 12.0)
		return FALSE;
	g_hash_table_iter_init(&iter, c->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;

		if (hypot(e->pos[0] - c->pos[0], e->pos[2] - c->pos[2]) < 7.0 && craft_control_is_foe(e))
			near++;
	}
	return near < 2;
}

/**
 * craft_brain_frame: (skip)
 * @b: a brain
 *
 * A frame: when nothing is going on, the next thing is decided and begun.
 */
void
craft_brain_frame(
	CraftBrain *b
){
	CraftClient *c = b->control->client;
	CraftBrainSense s;
	const gchar *chapter = "";
	const gchar *title = "";
	const gchar *text = "";
	const gchar *progress = "";
	guint number = 0;
	guint of = 0;
	guint state = 0;
	gboolean cheer = FALSE;
	gboolean there = FALSE;
	gdouble x = 0.0;
	gdouble z = 0.0;
	gint cell[3] = { 0, 0, 0 };
	gdouble lost[3] = { 0.0, 0.0, 0.0 };
	guint foe;
	const Read *r;
	g_autofree gchar *say = NULL;

	if (!b->on)
		return;
	if (c->state != CRAFT_CLIENT_PLAYING || c->items == NULL)
	{
		forget_place(b);
		return;
	}
	remember(b);
	if (!c->dead && c->on_ground)
		memcpy(b->stood, c->pos, sizeof b->stood);
	/* hurt, and not by hunger or thirst: who is at its side did it */
	{
		gdouble lost_ = b->health_seen - c->health;

		gboolean wants = c->food <= 0.0 || ((c->needs_flags & 1u) && c->thirst <= 0.0);

		if (lost_ > 0.4 && !(wants && lost_ <= 1.05) && !c->dead)
		{
			gint64 had = b->bitten;
			gdouble away;

			b->hurt_until = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
			/* (looked for among those it lets be as well) */
			b->bitten = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
			if (nearest_foe(b, 4.0, &away) == 0)
				b->bitten = had;
		}
		b->health_seen = c->health;
	}
	/* an enemy breaks off everything but a fight and a flight */
	if (b->call != NULL)
	{
		gdouble away;

		/* (nearly dead with no way to flee, what is not at its throat must not
		 * stop it digging out: it sat in a pit for a day, 0.97) */
		/* (whoever stands beside the track is no reason to stop a train for) */
		if (c->train != 0 && c->train_driving && fabs(c->train_dash[0]) > 1.0)
			return;
		if (!resting(b, "fight") && !resting(b, "flee") && b->doing != NULL && !g_str_has_prefix(b->doing, "fight") && !g_str_has_prefix(b->doing, "flee") &&
		    !g_str_has_prefix(b->doing, "respawn") && !g_str_has_prefix(b->doing, "heal") && c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->dead &&
		    g_get_monotonic_time() - b->began > G_USEC_PER_SEC && !resting(b, "gunman") && gunman_matters(b))
			craft_control_drop(b->control, "an enemy is near");
		else if (!resting(b, "fight") && nearest_foe(b, 6.0, &away) != 0 && !(c->health <= craft_brain_flees_at(foes_close(c)) && away >= 3.0 && resting(b, "flee")) && b->doing != NULL && !g_str_has_prefix(b->doing, "fight") && !g_str_has_prefix(b->doing, "flee") &&
		    !g_str_has_prefix(b->doing, "respawn") && strstr(b->doing, ": fight ") == NULL &&
		    !(b->hid && away >= 1.8 && craft_brain_shut_in(c)) && !(away >= 3.5 && walks_past(b)) && g_get_monotonic_time() - b->began > G_USEC_PER_SEC)
			craft_control_drop(b->control, "an enemy is near");
		/* (0.123: nor wait, dig or walk on with its head under water) */
		else if (c->air < AIR_GOES && b->doing != NULL && !g_str_has_prefix(b->doing, "flee") && !resting(b, "air") &&
		         g_get_monotonic_time() - b->began > G_USEC_PER_SEC)
			craft_control_drop(b->control, "its air is going");
		/* (nor does it work on in smoke: its head aches before it is hurt) */
		else if (c->room_bad >= AIR_BAD && b->doing != NULL && !g_str_has_prefix(b->doing, "heal") && !resting(b, "bad air") &&
		         (strstr(b->doing, ": smelt ") != NULL || strstr(b->doing, ": wait ") != NULL || strstr(b->doing, ": craft ") != NULL))
			craft_control_drop(b->control, "the air is bad in here");
		return;
	}
	if (g_get_monotonic_time() < b->next || b->asking || b->control->job != NULL)
		return;

	/* 1. how things stand */
	memset(&s, 0, sizeof(s));
	s.dead = c->dead;
	s.window = c->inventory_open || c->container_kind != NULL || c->book_open || c->research_open || c->board_open;
	s.health = c->health;
	s.food = c->food;
	s.water = (c->needs_flags & 1u) ? c->thirst : 20.0;
	foe = nearest_foe(b, 14.0, &s.foe);
	s.foes = foes_close(c);
	s.foe = (foe != 0 && (!resting(b, "fight") || g_get_monotonic_time() < b->bitten)) ? s.foe : -1.0;
	/* somebody who shoots: with a gun of its own it shoots back from where it is,
	 * without one it gets away from them */
	{
		gdouble far_;
		guint who = (c->mode == CRAFT_GAME_MODE_SURVIVAL && !s.dead && (s.foe < 0.0 || s.foe >= 3.0)) ? nearest_gunman(b, &far_) : 0;

		b->shot_at = who != 0;
		if (who != 0)
		{
			const CraftItemDef *with = weapon(c);
			const gboolean armed = with != NULL && c->combat != NULL && craft_combat_table_gun(c->combat, with->id) != NULL;
			const gboolean shoots = has_gun(c, who);

			/* (without one it runs while it is shot at, and goes its way otherwise:
			 * it ran to and fro before somebody who had not seen it, for ten
			 * minutes.  Who has only a knife is an enemy like any other) */
			/* (nor does it die of thirst in front of somebody who does not hit it) */
			if (shoots && (armed || g_get_monotonic_time() < b->hurt_until) && !resting(b, "gunman") &&
			    !(s.water <= 4.0 && far_ >= 12.0 && g_get_monotonic_time() >= b->hurt_until))
			{
				foe = who;
				s.foe = MIN(far_, 8.0);
				s.unarmed = !armed && far_ >= 4.0;
				/* (and not back into the same street five times) */
				if (s.unarmed && ++b->ran > 5)
				{
					b->ran = 0;
					rest(b, "gunman", 20 * G_USEC_PER_SEC);
					rest(b, "step", 40 * G_USEC_PER_SEC);
				}
			}
			b->shot_at = shoots;
		}
		/* (nor at somebody with a gun with a crowbar, from across the room) */
		if (foe != 0 && s.foe >= 5.0 && !s.unarmed && !resting(b, "gunman") && has_gun(c, foe))
		{
			const CraftItemDef *with = weapon(c);

			s.unarmed = with == NULL || c->combat == NULL || craft_combat_table_gun(c->combat, with->id) == NULL;
		}
	}
	/* on a long way, what is not at its heels is walked past: it fought every
	 * zombie between it and the village, and died of the tenth (0.97) */
	if (s.foe >= 3.5 && !b->shot_at && walks_past(b))
		s.foe = -1.0;
	/* walled in, what walks about overhead is none of its business */
	if (s.foe >= 1.8 && b->hid && craft_brain_shut_in(c))
		s.foe = -1.0;
	/* no way to flee: cornered it fights, and what is not that near cannot get here either */
	if (s.foe >= 0.0 && s.health <= craft_brain_flees_at(s.foes) && resting(b, "flee") && !s.dead)
	{
		if (s.foe < 3.0)
		{
			fight(b, CRAFT_BRAIN_RULE_FIGHT, foe, "fight");
			return;
		}
		s.foe = -1.0;
	}
	/* (0.123) under water with its air going: up, and out of the hole it shut
	 * itself into.  It dug through to the lake beside it for something to do by
	 * night, and sat there until it was drowned */
	if (c->air < AIR_GOES && !s.dead && !s.window && c->mode == CRAFT_GAME_MODE_SURVIVAL && !resting(b, "air"))
	{
		const gint x = (gint)floor(c->pos[0]);
		const gint y = (gint)floor(c->pos[1] + 0.1);
		const gint z = (gint)floor(c->pos[2]);
		gint up;

		rest(b, "air", G_USEC_PER_SEC);
		b->hid = FALSE;
		for (up = 2; up < 4 && !blocked(c, x, y + up, z); up++)
			;
		if (up < 4)
		{
			const guint16 id = lrg_voxel_world_get_voxel(c->world, x, y + up, z);
			const CraftItemDef *with = tool_for(c, lrg_voxel_block_registry_get_name(c->registry, id));
			JsonObject *o = json_object_new();

			json_object_set_double_member(o, "x", x);
			json_object_set_double_member(o, "y", y + up);
			json_object_set_double_member(o, "z", z);
			json_object_set_double_member(o, "seconds", 12.0);
			if (with != NULL)
				json_object_set_string_member(o, "with", with->name);
			act(b, CRAFT_BRAIN_RULE_FLEE, NULL, "dig", o);
		}
		else
		{
			JsonObject *o = with_string("key", "jump");

			json_object_set_double_member(o, "seconds", 2.5);
			act(b, CRAFT_BRAIN_RULE_FLEE, NULL, "key", o);
		}
		return;
	}
	s.medicine = !resting(b, "heal") && carried_one(c, is_medicine) != NULL;
	s.drink = !resting(b, "drink") && carried_one(c, is_drink) != NULL;
	s.meal = !resting(b, "eat") && carried_one(c, is_meal) != NULL;
	/* (0.108) raw meat waits for the furnace while that is full of metal: two
	 * pieces of mutton went down raw, and it died with seven of health hours
	 * later.  Who is really hungry does not wait */
	if (s.meal && b->kiln_on && c->food > HUNGRY_BELOW - 2.0 && craft_item_registry_cooked(c->items, carried_one(c, is_meal)) != NULL)
		s.meal = FALSE;
	/* (at night there is nothing to hunt from down there: it is as hungry by
	 * morning whether it digs or sits, and sat through two nights, 0.101) */
	s.food_rests = resting(b, "food") ||
	               (c->food > STARVING && c->world_time % 24000u >= 13000u && c->world_time % 24000u < 23000u && c->mode == CRAFT_GAME_MODE_SURVIVAL &&
	                !c->grid_on && craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD && under_way(c));
	graze(b);
	if (s.food > STARVING || s.meal)
		b->hunts = 0;
	/* (by day and in the open, and only until there is something in the bag) */
	{
		gdouble near_by;

		s.game = c->mode == CRAFT_GAME_MODE_SURVIVAL && !c->grid_on && c->vehicle == 0 && c->train == 0 && !under_ground(c) &&
		         ((larder(c) < LARDER && nearest_of(b, game, 24.0, &near_by) != 0) ||
		          (wants_wool(b) && nearest_of(b, sheep, 32.0, &near_by) != 0) ||
		          /* (nothing heals below eighteen: it went about for half an hour with
		           * eight hearts' halves left and fifteen of food, 0.98) */
		          (c->health <= 12.0 && c->food < 18.0 && nearest_of(b, game, 48.0, &near_by) != 0));
	}
	/* (the grid modes have houses for the night, and bodies that are searched) */
	{
		guint t = (guint)(c->world_time % 24000u);
		/* (what walked at night is still about at first light,
		 * and what stands round the hole is waited out for a while longer: it
		 * climbed out at six into three of them, 0.98) */
		gboolean dark = t >= 13000u || t < 400u || (b->hid && t < 2500u && c->food > 0 && foe != 0 && craft_brain_shut_in(c));
		gboolean afoot = c->mode == CRAFT_GAME_MODE_SURVIVAL && c->vehicle == 0 && c->train == 0 && !c->flying && !c->grid_on;
		gboolean out_to_fight = b->step == CRAFT_BRAIN_STEP_FIGHT && s.health >= 16.0;

		/* (nobody sits out nine minutes on an empty stomach: it took no four of
		 * them to starve in the hole, 0.99) */
		gboolean starves = c->food <= FAMISHED && larder(c) == 0;
		gboolean too_long = b->night_since != 0 && g_get_monotonic_time() - b->night_since > NIGHT_MOST;

		/* (the other worlds have no such night; a floor under a roof is
		 * somebody's, and that of a camper or a car is no block of the world) */
		s.night = dark && !starves && afoot && (b->hid ? !craft_brain_deep_down(c) : !under_way(c)) && !out_to_fight && !resting(b, "night") &&
		          craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD &&
		          (b->hid || b->hole != G_MININT || (!under_roof(c) && blocked(c, (gint)floor(c->pos[0]), (gint)floor(c->pos[1] - 0.95), (gint)floor(c->pos[2]))));
		/* (0.110) next to dead, with a full stomach: nothing else until that has
		 * healed.  It went on its way with two of health, and the next zombie had it */
		/* (0.125: in the modes with a grid as well.  They have no night's hole, and
		 * so no mending either: with two of health and the man who shot it round
		 * the corner it went on to the next house, eight times) */
		b->mends = (afoot || (c->grid_on && c->mode == CRAFT_GAME_MODE_SURVIVAL)) && !s.dead && craft_brain_mends(b->mends, c->health, c->food);
		if (b->mends && afoot && !resting(b, "night") && (b->hid || b->hole != G_MININT || !under_roof(c)) && craft_dimension_at(c->pos[0], c->pos[2]) == CRAFT_DIMENSION_OVERWORLD)
			s.night = TRUE;
		dark |= b->mends && afoot;
		if (!dark)
			b->hole = b->hid ? b->hole : G_MININT;
		if (too_long && b->hid)
			rest(b, "night", 5 * 60 * G_USEC_PER_SEC);
		if ((!dark || too_long || starves) && b->hid && !s.dead && !s.window && s.foe < 0.0)
		{
			b->hid = FALSE;
			b->pit = b->hole;
			b->pit_tries = 0;
			b->hole = G_MININT;
			b->night_since = 0;
			act(b, CRAFT_BRAIN_RULE_NIGHT, NULL, "surface", NULL);
			return;
		}
		/* (nothing of it lies anywhere: that place is as good as any again) */
		if (!s.dead && b->deaths > 0 && (c->body_marks == NULL || c->body_marks->len == 0) && g_get_monotonic_time() - b->died_at > 30 * G_USEC_PER_SEC)
			b->deaths = 0;
		/* (twice dead in the same place: what lies there may lie) */
		/* (0.122: with the grid as well, where all of it lies on a body: what it had
		 * for its hideout stayed in the street, and it began anew twelve times) */
		s.lost = c->mode == CRAFT_GAME_MODE_SURVIVAL && c->vehicle == 0 && c->train == 0 && !c->flying && b->deaths < 2 && b->fetches < FETCH_LEGS && !resting(b, "fetch") && lost_at(b, lost);
	}
	if (c->guide != NULL)
		g_variant_get(c->guide, "(&s&s&s&suuubddb&s)", &chapter, &title, &text, &progress, &number, &of, &state, &cheer, &x, &z, &there, NULL);
	if (*title != '\0' && state == 1)
	{
		say = craft_client_guide_text(c, text);
		r = g_hash_table_lookup(b->known, say);
		s.step = (r != NULL) ? r->step : CRAFT_BRAIN_STEP_WAIT;
		s.understood = r != NULL;
		s.step_rests = resting(b, "step");
		if (r != NULL)
		{
			g_autofree gchar *both = g_strdup_printf("%s. %s", title, say);

			/* (a step that is shown again, after a meal: it went by the words of
			 * the meal, and looked into the furnace for a whole day, 0.97) */
			if (g_strcmp0(b->read, both) != 0)
			{
				g_free(b->read);
				b->read = g_steal_pointer(&both);
				b->uses = 0;
				/* (the same step read anew keeps what it is not) */
				if (g_strcmp0(b->wrong_for, b->read) != 0)
				{
					g_hash_table_remove_all(b->wrong);
					g_clear_pointer(&b->wrong_for, g_free);
				}
			}
			b->step = r->step;
			g_free(b->target);
			b->target = g_strdup(r->target);
			/* (and whatever the siding is read as, it is fetched by train) */
			if (strstr(b->read, "siding leaves the line") != NULL)
				b->step = CRAFT_BRAIN_STEP_DRIVE;
			/* ("place a chest and keep in it": that is not the secure container) */
			if (b->step == CRAFT_BRAIN_STEP_STOW && b->target != NULL && strstr(b->read, "ecure") == NULL &&
			    lrg_voxel_block_registry_lookup(c->registry, b->target) != LRG_VOXEL_AIR)
				b->step = CRAFT_BRAIN_STEP_PLACE;
			/* (to use what has no name is to look what there is) */
			if (b->step == CRAFT_BRAIN_STEP_USE && b->target == NULL)
				b->step = CRAFT_BRAIN_STEP_SEARCH;
		}
	}
	/* (where its refinery stands, for when it does not any more) */
	{
		gdouble site[2];

		if (own_at(b, "refinery", &site[0], &site[1]))
		{
			memcpy(b->site, site, sizeof(b->site));
			b->has_site = TRUE;
		}
	}
	b->led = there;
	b->far_to_go = there && s.step != CRAFT_BRAIN_STEP_NONE && hypot(x - c->pos[0], z - c->pos[2]) > 60.0;
	/* coal into the generator whose window is open */
	if (b->halves == 2 && s.window)
	{
		const GArray *slots = craft_input_slots();
		const CraftScreenSlot *top = NULL;
		guint i;

		b->halves = 0;
		for (i = 0; slots != NULL && i < slots->len; i++)
		{
			const CraftScreenSlot *q = &g_array_index(slots, CraftScreenSlot, i);

			if (q->box >= 0 && (top == NULL || q->y < top->y))
				top = q;
		}
		if (top != NULL)
		{
			JsonObject *o = json_object_new();

			json_object_set_double_member(o, "x", top->x + top->size / 2);
			json_object_set_double_member(o, "y", top->y + top->size / 2);
			act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
			return;
		}
	}
	if (b->stoking && s.window && b->halves == 1)
	{
		JsonObject *o = with_string("item", "coal");

		b->stoking = FALSE;
		b->halves = 2;
		json_object_set_boolean_member(o, "own", TRUE);
		json_object_set_string_member(o, "button", "right");
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
		return;
	}
	if (b->stoking && s.window)
	{
		JsonObject *o = with_string("item", "coal");

		b->stoking = FALSE;
		json_object_set_boolean_member(o, "shift", TRUE);
		json_object_set_boolean_member(o, "own", TRUE);
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
		return;
	}
	/* (not while it works: its samples lie in it until it is done, 0.105) */
	if (b->emptying && s.window && g_strcmp0(c->container_kind, "research_desk") == 0 && desk_works(c))
	{
		b->emptying = FALSE;
		b->leftover = TRUE;
		rest(b, "studying", 30 * G_USEC_PER_SEC);
	}
	/* what the desk did not use comes out again, stack by stack */
	if (b->emptying && s.window && g_strcmp0(c->container_kind, "research_desk") == 0)
	{
		guint i;

		for (i = 0; i < c->container_size && i < 9; i++)
			if (!craft_item_stack_is_empty(&c->container[i]) && !resting(b, "take back"))
			{
				JsonObject *o = with_string("item", craft_item_registry_get(c->items, c->container[i].item)->name);

				/* (once for each slot: what does not come stays) */
				if (++b->taken > c->container_size)
					rest(b, "take back", RESTS);
				json_object_set_boolean_member(o, "shift", TRUE);
				act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", o);
				return;
			}
		b->emptying = FALSE;
		b->taken = 0;
		b->fed_node = -1;
	}
	/* and the chemical plant (0.117) */
	if (b->planting && s.window && g_strcmp0(c->container_kind, "plant") == 0 && plant_window(b))
		return;
	/* and a machine */
	if ((b->work_phase == WORK_LOAD || b->work_phase == WORK_COLLECT) && s.window && g_strcmp0(c->container_kind, "processor") == 0 && work_window(b))
		return;
	/* the desk is worked before its window is shut */
	if (b->study >= 0 && s.window && g_strcmp0(c->container_kind, "research_desk") == 0)
	{
		if (at_the_desk(b))
			return;
		b->study = -1;
	}
	/* and a refinery told what to fill (0.113) */
	if (b->tapping && s.window && g_strcmp0(c->container_kind, "refinery") == 0)
	{
		static const gchar *const stopped = "text:Stopped: full of ";
		g_autofree gchar *of = NULL;
		GVariantIter iter;
		const gchar *line;

		/* (it stands still for want of room: that goes out first) */
		b->tapping = FALSE;
		if (c->container_props != NULL)
		{
			g_variant_iter_init(&iter, c->container_props);
			while (g_variant_iter_next(&iter, "{&sv}", &line, NULL))
				if (g_str_has_prefix(line, stopped) && strchr(line + strlen(stopped), '.') != NULL)
				{
					g_free(of);
					of = g_strndup(line + strlen(stopped), (gsize)(strchr(line + strlen(stopped), '.') - line) - strlen(stopped));
				}
		}
		{
			g_autofree gchar *first = (of != NULL) ? g_strdup_printf("Fill: %s", of) : NULL;

			act(b, CRAFT_BRAIN_RULE_STEP, NULL, "click", with_string("text", (first != NULL) ? first : b->tap));
		}
		return;
	}
	/* a searched box is emptied before its window is shut */
	/* (0.135) into the cabinet, a stack at a time */
	if (b->stashing > 0)
	{
		const CraftItemDef *out = (s.window && c->container_kind != NULL) ? least_worth(b) : NULL;
		JsonObject *o;

		b->stashing = (out != NULL) ? b->stashing - 1 : 0;
		if (out != NULL)
		{
			o = with_string("item", out->name);
			json_object_set_boolean_member(o, "shift", TRUE);
			json_object_set_boolean_member(o, "own", TRUE);
			act(b, CRAFT_BRAIN_RULE_LOOT, NULL, "click", o);
			return;
		}
	}
	if (b->looting && s.window && c->container_kind != NULL)
	{
		guint i;

		b->looting = FALSE;
		for (i = 0; i < c->container_size; i++)
			if (!craft_item_stack_is_empty(&c->container[i]))
			{
				act(b, CRAFT_BRAIN_RULE_LOOT, NULL, "click", with_string("text", "Take all"));
				b->emptied = TRUE;
				return;
			}
		/* (0.123) the toolbox by the siding is empty: what was in it lies with a
		 * body of its own, however often it died over there.  It opened the box
		 * thirteen times, twice, and the wrench lay forty blocks off */
		if (b->at_siding && b->car_boxed && !b->car_mended && hypot(b->siding[0] + 66.0 - c->pos[0], b->siding[1] + 14.0 - c->pos[2]) < 8.0 &&
		    c->body_marks != NULL && c->body_marks->len > 0)
		{
			for (i = 0; i + 2 < c->body_marks->len; i += 3)
			{
				g_autofree gchar *mark = g_strdup_printf("mark %.0f %.0f", floor(g_array_index(c->body_marks, gdouble, i)), floor(g_array_index(c->body_marks, gdouble, i + 2)));

				g_hash_table_remove(b->rests, mark);
			}
			note(b, "the toolbox is empty: what was in it is with what it lost");
			g_hash_table_remove(b->rests, "fetch");
			b->deaths = 0;
			b->fetches = 0;
			b->car_goes = 0;
			rest(b, "siding", 90 * G_USEC_PER_SEC);
		}
	}
	/* (0.128) what it looks for is in there and did not fit: room is made and
	 * the box opened again.  Six batteries stayed in six boxes, and it looked
	 * through five hundred more */
	else if (b->emptied && s.window && c->container_kind != NULL && b->target != NULL)
	{
		guint i;

		b->emptied = FALSE;
		for (i = 0; i < c->container_size; i++)
		{
			const CraftItemDef *def = craft_item_stack_is_empty(&c->container[i]) ? NULL : craft_item_registry_get(c->items, c->container[i].item);

			if (def == NULL || strcmp(def->name, b->target) != 0)
				continue;
			if (memcmp(b->kept, b->box, sizeof(b->kept)) != 0)
				b->kept_n = 0;
			memcpy(b->kept, b->box, sizeof(b->kept));
			if (b->kept_n++ < 4)
			{
				g_autofree gchar *key = g_strdup_printf("%d %d %d", b->box[0], b->box[1], b->box[2]);

				g_hash_table_remove(b->searched, key);
				b->no_room = 3;
				note(b, "there is no room for the %s: it makes some", b->target);
			}
			break;
		}
	}
	s.loot = !s.window && box_near(b, cell);
	/* the drive is over, or the tank is empty: out of the cab, or walking would
	 * work the throttle */
	if ((c->train != 0 || c->vehicle != 0) &&
	    (b->step != CRAFT_BRAIN_STEP_DRIVE || (c->train != 0 && c->train_driving && c->train_dash[3] <= 0.02 && fabs(c->train_dash[0]) < 0.6)) && !s.dead && !s.window && !resting(b, "out"))
	{
		rest(b, "out", 3 * G_USEC_PER_SEC);
		if (b->step == CRAFT_BRAIN_STEP_DRIVE)
			b->dry = c->train;
		act(b, CRAFT_BRAIN_RULE_STEP, NULL, "key", with_string("key", "sneak"));
		return;
	}
	/* the furnace before its bench */
	if (b->unblocks && !s.window && !s.dead && s.foe < 0.0)
	{
		const CraftItemDef *with = tool_for(c, "furnace");

		b->unblocks = FALSE;
		if (with != NULL && with->tool == CRAFT_TOOL_PICKAXE && craft_control_nearest(b->control, "furnace", 5, TRUE, cell))
		{
			JsonObject *o = with_string("block", "furnace");

			json_object_set_int_member(o, "count", 1);
			json_object_set_double_member(o, "seconds", 15.0);
			json_object_set_string_member(o, "with", with->name);
			act(b, CRAFT_BRAIN_RULE_STEP, NULL, "dig", o);
			return;
		}
	}
	/* full pockets: out with what it has too much of */
	{
		GPtrArray *said = b->control->said;
		gboolean full = FALSE;
		guint i;

		for (i = said->len; i > 0 && b->control->said_n - (said->len - i) > b->heard; i--)
			/* (0.134: nothing is thrown away for a stone it did not want) */
			full |= g_str_has_prefix(g_ptr_array_index(said, i - 1), "No room") &&
			        !(c->grid_on && craft_control_only_rubble(g_ptr_array_index(said, i - 1), (b->getting != NULL) ? b->getting : b->target));
		/* (what a box still holds is worth more than what fills the pockets: the
		 * wrench stayed in it for a dozen saplings, 0.122) */
		if (full && c->grid_on && b->no_room == 0 && !s.window && !s.dead)
			b->no_room = 3;
		full |= b->no_room > 0;
		if (!s.window && !s.dead)
			b->heard = b->control->said_n;
		if (full && !s.window && !s.dead && s.foe < 0.0 && stashes(b))
			return;
		if (full && !s.window && !s.dead && s.foe < 0.0 && (b->no_room > 0 || !resting(b, "drop")))
		{
			const CraftItemDef *out = not_wanted(b, surplus(c, b->target, b->read));

			if (out == NULL && !c->grid_on)
				out = not_wanted(b, ballast(c, b->target));
			if (out == NULL && !c->grid_on)
				out = not_wanted(b, oddment(c, b->target, b->read));
			if (out == NULL && !c->grid_on)
				out = not_wanted(b, leftover(c, b->target, b->read));
			/* (in a rig and two pockets everything is in the way of something: it
			 * could not make four planks for all its seeds and a gold watch, 0.121) */
			if (out == NULL && c->grid_on && b->no_room > 0)
				out = not_wanted(b, least_worth(b));
			/* (everything is good for something, and nothing can be made any more:
			 * out with what is good for the least, 0.117) */
			if (out == NULL && !c->grid_on && b->crammed >= 1)
			{
				static const gchar *const least[] = {
					"moss_block", "red_mushroom", "brown_mushroom", "electronic_scrap", "glow_crystal", "leather", "dirt", "wool", "paper",
					"incandescent_lamp", "red_sand", "raw_tin", NULL
				};

				for (i = 0; least[i] != NULL && out == NULL; i++)
					if (craft_control_count(b->control, least[i]) > 0 && g_strcmp0(b->target, least[i]) != 0 && g_strcmp0(b->lacks, least[i]) != 0 && g_strcmp0(b->getting, least[i]) != 0)
						out = craft_item_registry_get(c->items, craft_item_registry_lookup(c->items, least[i]));
			}
			rest(b, "drop", 8 * G_USEC_PER_SEC);
			b->no_room = (b->no_room > 0 && out != NULL) ? b->no_room - 1 : 0;
			if (out != NULL)
			{
				act(b, CRAFT_BRAIN_RULE_LOOT, "drop", "drop", out_with(c, out, b->target));
				return;
			}
		}
		/* (and rubble before they are full: fourteen stacks of it were carried
		 * about, and the ore lay at the feet with no room for it, 0.98.1) */
		/* (in a pit it picks the same up again with the next step: four times in
		 * one place, and then only when nothing else fits, 0.105) */
		else if (!full && !s.window && !s.dead && s.foe < 0.0 && !c->grid_on && !resting(b, "drop") &&
		         pockets_free(c) < ((b->threw >= 4 && hypot(b->threw_at[0] - c->pos[0], b->threw_at[1] - c->pos[2]) < 8.0) ? 1u : 5u))
		{
			const CraftItemDef *out = not_wanted(b, rubble(c, b->target));

			if (out == NULL)
				out = not_wanted(b, ballast(c, b->target));
			if (out == NULL && pockets_free(c) < 3u)
				out = not_wanted(b, oddment(c, b->target, b->read));
			if (out == NULL && pockets_free(c) < 3u)
				out = not_wanted(b, leftover(c, b->target, b->read));
			if (out != NULL)
			{
				rest(b, "drop", G_USEC_PER_SEC);
				if (hypot(b->threw_at[0] - c->pos[0], b->threw_at[1] - c->pos[2]) >= 8.0)
				{
					b->threw = 0;
					b->threw_at[0] = c->pos[0];
					b->threw_at[1] = c->pos[2];
				}
				b->threw++;
				act(b, CRAFT_BRAIN_RULE_LOOT, "drop", "drop", out_with(c, out, b->target));
				return;
			}
		}
	}

	/* 2. what comes first */
	{
		CraftBrainRule rule = craft_brain_decide(&s);

		/* (down there without a pickaxe nothing else matters, not even supper: there
		 * is none in the rock) */
		if ((rule == CRAFT_BRAIN_RULE_STEP || rule == CRAFT_BRAIN_RULE_FIND_FOOD || rule == CRAFT_BRAIN_RULE_FETCH ||
		     rule == CRAFT_BRAIN_RULE_LOOT || rule == CRAFT_BRAIN_RULE_ROAM) && b->work_phase == WORK_NONE)
		{
			/* (between its own machines: over them, 0.119) */
			if (b->hemmed)
			{
				b->hemmed = FALSE;
				if (craft_control_hemmed(c) && !resting(b, "over the machines"))
				{
					rest(b, "over the machines", RESTS / 6);
					act(b, rule, NULL, "surface", NULL);
					return;
				}
			}
			/* (out of the night's hole before anything: from its bottom no way leads
			 * to the table, and there is no room to put another down) */
			if (b->pit != G_MININT && (c->pos[1] >= b->pit - 0.5 || craft_brain_deep_down(c) || ++b->pit_tries > 4))
				b->pit = G_MININT;
			if (b->pit != G_MININT)
			{
				act(b, rule, NULL, "surface", NULL);
				return;
			}
			/* (once on its way out it goes all the way) */
			if (b->homeward && !craft_brain_deep_down(c) && !under_ground(c))
				b->homeward = FALSE;
			if (b->homeward && goes_back(b, rule))
				return;
			/* (with a grid: it stays where it is until that has healed) */
			if (b->mends && c->grid_on && c->vehicle == 0)
			{
				if (!resting(b, "mends"))
					note(b, "%.0f of health: it waits until that has healed", c->health);
				rest(b, "mends", 30 * G_USEC_PER_SEC);
				/* (0.126: not where they see it, nor where it has just been hit
				 * again: three waited out in the street were shot there) */
				{
					gdouble off = 48.0;
					guint who = nearest_gunman(b, &off);
					const CraftClientEntity *e = (who != 0) ? g_hash_table_lookup(c->entities, GUINT_TO_POINTER(who)) : NULL;
					gboolean hit = b->mend_health > 0.0 && c->health < b->mend_health - 0.5;

					b->mend_health = c->health;
					if ((e != NULL || hit) && !resting(b, "hides"))
					{
						gdouble dx = (e != NULL) ? c->pos[0] - e->pos[0] : sin(b->roam * G_PI / 180.0);
						gdouble dz = (e != NULL) ? c->pos[2] - e->pos[2] : cos(b->roam * G_PI / 180.0);
						gdouble d = MAX(hypot(dx, dz), 0.1);
						JsonObject *o = json_object_new();

						json_object_set_double_member(o, "x", floor(c->pos[0] + dx / d * 30.0));
						json_object_set_double_member(o, "z", floor(c->pos[2] + dz / d * 30.0));
						json_object_set_double_member(o, "within", 6.0);
						json_object_set_double_member(o, "seconds", 15.0);
						act(b, CRAFT_BRAIN_RULE_FLEE, "hides", "walk", o);
						return;
					}
				}
				waits(b, CRAFT_BRAIN_RULE_HEAL);
				return;
			}
			/* (0.108: down to its things without a pickaxe, and up again for want
			 * of one before it had touched any of them, thirteen times.  There is
			 * one among them) */
			if (rule != CRAFT_BRAIN_RULE_FETCH && stranded(b, rule))
				return;
		}
	}
	/* the air is bad (0.104): what smokes goes, then up and out.  It smelted on
	 * in its hole and was dead nine seconds later */
	if (!s.dead && !s.window && c->room_bad >= AIR_BAD && !(s.foe >= 0.0 && s.foe < 3.0) && !resting(b, "bad air"))
	{
		const CraftItemDef *with = tool_for(c, "furnace");

		if (with != NULL && with->tool == CRAFT_TOOL_PICKAXE && !resting(b, "smoking furnace") && craft_control_nearest(b->control, "furnace", 4, TRUE, cell))
		{
			JsonObject *o = with_string("block", "furnace");

			rest(b, "smoking furnace", RESTS / 6);
			json_object_set_int_member(o, "count", 1);
			json_object_set_double_member(o, "seconds", 12.0);
			json_object_set_string_member(o, "with", with->name);
			act(b, CRAFT_BRAIN_RULE_HEAL, NULL, "dig", o);
			return;
		}
		/* (with its bench, when it is not hurt yet: a second's work, and without it
		 * it scratched itself up by hand once more, 0.119) */
		if (c->health >= 12.0 && takes_along(b, CRAFT_BRAIN_RULE_HEAL, TRUE))
			return;
		rest(b, "smelt below", 4 * RESTS);
		/* (in a house it is up already) */
		rest(b, "bad air", RESTS / 6);
		act(b, CRAFT_BRAIN_RULE_HEAL, "bad air", "surface", NULL);
		return;
	}
	/* whoever lies about has things on them, guns and rounds before all */
	if (!s.dead && !s.window && s.foe < 0.0 && c->grid_on && c->vehicle == 0 && c->train == 0 && s.health > 8.0)
	{
		guint corpse = corpse_near(b);

		if (corpse != 0)
		{
			g_autofree gchar *id = g_strdup_printf("%u", corpse);
			g_autofree gchar *key = g_strdup_printf("body %u", corpse);

			rest(b, key, 10 * 60 * G_USEC_PER_SEC);
			b->looting = TRUE;
			act(b, CRAFT_BRAIN_RULE_LOOT, NULL, "use", with_string("entity", id));
			return;
		}
	}
	/* (frozen four times within sight of its heated car, 0.122) */
	if (!s.dead && !s.window && s.foe < 0.0 && (cools_down(b) || quenches(b) || warms_up(b)))
		return;
	switch (craft_brain_decide(&s))
	{
	case CRAFT_BRAIN_RULE_RESPAWN:
		/* (and from where: a deadly fall left nothing to find its cause by) */
		note(b, "it died: %s It last stood at %.0f %.0f %.0f, and lies at %.0f %.0f %.0f", c->died_of != NULL ? c->died_of : "Nobody knows of what.",
		     floor(b->stood[0]), floor(b->stood[1]), floor(b->stood[2]), floor(c->pos[0]), floor(c->pos[1]), floor(c->pos[2]));
		b->fetches = 0;
		b->pit = G_MININT;
		/* (0.98: the second before it had its things back; a day later in the same mine it
		 * left everything for the bronze lying there, and began anew) */
		b->deaths = (b->deaths > 0 && g_get_monotonic_time() - b->died_at < SAME_DEATH && hypot(c->pos[0] - b->died[0], c->pos[2] - b->died[1]) < 16.0)
		            ? b->deaths + 1 : 1;
		b->died_at = g_get_monotonic_time();
		b->buried = FALSE;
		b->fetch_kit = 0;
		b->fetch_side = 0;
		b->fetch_there = FALSE;
		b->mends = FALSE;
		b->bitten = 0;
		/* (what it rested from belongs to its last life) */
		g_hash_table_remove(b->rests, "fetch");
		b->died[0] = c->pos[0];
		b->died[1] = c->pos[2];
		b->hid = FALSE;
		b->hole = G_MININT;
		b->night_since = 0;
		act(b, CRAFT_BRAIN_RULE_RESPAWN, NULL, "respawn", NULL);
		break;
	case CRAFT_BRAIN_RULE_NIGHT:
		/* a bed first: the night is over in a moment */
		if (!b->hid && !(b->mends && under_way(c)) && !resting(b, "bed") && c->world_time % 24000u >= 13000u && c->world_time % 24000u < 22500u)
		{
			if (sleeps(b, CRAFT_BRAIN_RULE_NIGHT))
				break;
			if (makes_bed(b, CRAFT_BRAIN_RULE_NIGHT))
				break;
		}
		if (b->hid && craft_brain_shut_in(c) && studies_below(b, title))
			break;
		/* (shut in, with a good pickaxe and wood for the next: down and to work
		 * till morning, as the guide has it, instead of sitting there) */
		/* (0.101: a worn pickaxe is no reason to sit there, with what makes the
		 * next in the bag; it sat through three nights of three) */
		/* (nor while the desk beside it is at work: the way down went through it,
		 * 0.103) */
		if (craft_brain_shut_in(c) && b->hid && !b->mends && !resting(b, "studying") && (pickaxe_left(c) >= 3 * SPENT || spare_pickaxe(b)) && (c->food > STARVING || larder(c) > 0) &&
		    !resting(b, "night shift"))
		{
			rest(b, "night shift", RESTS);
			if ((pickaxe_left(c) < 3 * SPENT && !resting(b, "make stone_pickaxe"))
			    ? obtain(b, CRAFT_BRAIN_RULE_NIGHT, "stone_pickaxe", (guint)craft_control_count(b->control, "stone_pickaxe") + 1)
			    : stocks_up(b, CRAFT_BRAIN_RULE_NIGHT, FALSE, TRUE))
			{
				/* (it only made or picked up something: still walled in, and on in a moment) */
				if (g_strcmp0(b->key, "mine") != 0)
				{
					rest(b, "night shift", 0);
					break;
				}
				b->hid = FALSE;
				b->hole = G_MININT;
				b->night_since = 0;
				break;
			}
		}
		if (!dig_in(b))
		{
			/* (a step aside, and again: a cave below, a lake, no block for the lid) */
			rest(b, "night", 5 * G_USEC_PER_SEC);
			b->hole = G_MININT;
			b->hid = FALSE;
			b->night_since = 0;
			roam(b, CRAFT_BRAIN_RULE_NIGHT);
		}
		break;
	case CRAFT_BRAIN_RULE_FETCH:
	{
		JsonObject *o;
		gdouble d = hypot(lost[0] - c->pos[0], lost[2] - c->pos[2]);
		guint piece = piece_near(b, lost);
		guint body = c->grid_on ? body_near(b, lost) : 0;

		/* the body itself: opened, and all taken out of it */
		if (body != 0)
		{
			g_autofree gchar *id = g_strdup_printf("%u", body);
			g_autofree gchar *key = g_strdup_printf("body %u", body);

			rest(b, key, 30 * G_USEC_PER_SEC);
			b->fetches++;
			b->looting = TRUE;
			act(b, CRAFT_BRAIN_RULE_FETCH, NULL, "use", with_string("entity", id));
			break;
		}

		/* there: from one piece to the next */
		if (piece != 0)
		{
			g_autofree gchar *id = g_strdup_printf("%u", piece);
			g_autofree gchar *key = g_strdup_printf("piece %u", piece);

			rest(b, key, 2 * RESTS);
			o = with_string("entity", id);
			json_object_set_double_member(o, "within", 1.0);
			json_object_set_double_member(o, "seconds", 12.0);
			act(b, CRAFT_BRAIN_RULE_FETCH, NULL, "walk", o);
			break;
		}
		/* it lies in the rock: a pickaxe first (the server keeps for days what
		 * somebody lost by dying, so there is time for one) */
		if (b->buried && pickaxe_left(c) < 2 * SPENT)
		{
			if (++b->fetch_kit > 14 || !obtain(b, CRAFT_BRAIN_RULE_FETCH, "stone_pickaxe", (guint)craft_control_count(b->control, "stone_pickaxe") + 1))
			{
				b->fetch_kit = 0;
				rest(b, "fetch", RESTS);
			}
			break;
		}
		/* (over to another side of it first, far enough for a stair down) */
		if (b->buried && d < 40.0 && b->fetch_side > 0 && !b->fetch_there)
		{
			const gint *to = beside[(b->fetch_side - 1) & 3u];

			b->fetch_there = TRUE;
			o = json_object_new();
			json_object_set_double_member(o, "x", floor(lost[0]) + to[0] * 30);
			json_object_set_double_member(o, "z", floor(lost[2]) + to[1] * 30);
			json_object_set_double_member(o, "within", 3.0);
			json_object_set_double_member(o, "seconds", 40.0);
			json_object_set_boolean_member(o, "dig", FALSE);
			act(b, CRAFT_BRAIN_RULE_FETCH, NULL, "walk", o);
			break;
		}
		/* from over there a stair straight to it: a walk would go back to where it
		 * is right over it, and that is the pond.  What is dug for is the ground
		 * it lies on */
		if (b->buried && d >= 4.0 && d < 40.0 && b->fetch_side > 0)
		{
			gint y = (gint)floor(lost[1] + 0.05) - 1;
			gint k;

			for (k = 0; k < 4 && !blocked(c, (gint)floor(lost[0]), y - k, (gint)floor(lost[2])); k++)
				;
			if (k < 4)
			{
				const CraftItemDef *with = tool_for(c, "stone");

				b->fetches++;
				o = json_object_new();
				json_object_set_double_member(o, "x", floor(lost[0]));
				json_object_set_double_member(o, "y", y - k);
				json_object_set_double_member(o, "z", floor(lost[2]));
				json_object_set_boolean_member(o, "straight", TRUE);
				json_object_set_double_member(o, "seconds", 150.0);
				if (with != NULL)
					json_object_set_string_member(o, "with", with->name);
				act(b, CRAFT_BRAIN_RULE_FETCH, "fetch", "dig", o);
				break;
			}
		}
		o = json_object_new();
		b->fetches++;
		/* (there, and still marked: it cannot be got at) */
		/* (and once more a little later, when the bag may have room for it: it
		 * came back five hundred blocks for three pieces it could not take, 0.115) */
		if (d < 2.5)
		{
			rest(b, "fetch", 2 * RESTS);
			if (resting(b, "fetched"))
				b->fetches = FETCH_LEGS;
			rest(b, "fetched", 15 * 60 * G_USEC_PER_SEC);
		}
		json_object_set_double_member(o, "x", floor(lost[0]));
		/* (its height only from near: far off nothing is loaded to stand on) */
		if (d < 40.0)
			json_object_set_double_member(o, "y", floor(lost[1] + 0.05));
		json_object_set_double_member(o, "z", floor(lost[2]));
		json_object_set_double_member(o, "within", (d < 40.0) ? 1.2 : 6.0);
		json_object_set_boolean_member(o, "dig", b->buried && d < 40.0);
		/* (as long as the way is: 45 s for 120 blocks were never enough, and
		 * then it rested) */
		json_object_set_double_member(o, "seconds", (b->buried && d < 40.0) ? 120.0 : CLAMP(20.0 + d / 2.5, 45.0, 150.0));
		act(b, CRAFT_BRAIN_RULE_FETCH, "fetch", "walk", o);
		break;
	}
	case CRAFT_BRAIN_RULE_FLEE:
	{
		JsonObject *o;
		gint to[3] = { 0, 0, 0 };

		/* (nowhere to run to: with its back to the wall it hits back, instead of
		 * being bitten while it walks against a tree) */
		if (!way_out(c, to))
		{
			rest(b, "flee", 5 * G_USEC_PER_SEC);
			fight(b, CRAFT_BRAIN_RULE_FIGHT, foe, "fight");
			break;
		}
		o = json_object_new();
		json_object_set_double_member(o, "x", to[0]);
		json_object_set_double_member(o, "y", to[1]);
		json_object_set_double_member(o, "z", to[2]);
		json_object_set_double_member(o, "within", 1.5);
		json_object_set_double_member(o, "seconds", 12.0);
		act(b, CRAFT_BRAIN_RULE_FLEE, "flee", "walk", o);
		break;
	}
	case CRAFT_BRAIN_RULE_FIGHT:
		fight(b, CRAFT_BRAIN_RULE_FIGHT, foe, "fight");
		break;
	case CRAFT_BRAIN_RULE_CLOSE:
		act(b, CRAFT_BRAIN_RULE_CLOSE, NULL, "key", with_string("key", "ESCAPE"));
		break;
	case CRAFT_BRAIN_RULE_HEAL:
		take_in(b, CRAFT_BRAIN_RULE_HEAL, "heal", carried_one(c, is_medicine));
		break;
	case CRAFT_BRAIN_RULE_DRINK:
		take_in(b, CRAFT_BRAIN_RULE_DRINK, "drink", carried_one(c, is_drink));
		break;
	case CRAFT_BRAIN_RULE_EAT:
		/* (one that starves does not wait for the fire) */
		if (c->food > STARVING && craft_item_registry_cooked(c->items, carried_one(c, is_meal)) != NULL && cooks(b, CRAFT_BRAIN_RULE_EAT, 1))
			break;
		take_in(b, CRAFT_BRAIN_RULE_EAT, "eat", carried_one(c, is_meal));
		break;
	case CRAFT_BRAIN_RULE_FIND_FOOD:
	{
		gdouble away;
		guint id;

		/* (up with the bed first: it woke up hungry, went off after a cow and
		 * had none for the next night, 0.98) */
		if (fetches_bed(b, CRAFT_BRAIN_RULE_FIND_FOOD))
			break;
		if (craft_control_count(b->control, "bed") == 0 && bed_near(b, 5) != NULL && takes_along(b, CRAFT_BRAIN_RULE_FIND_FOOD, FALSE))
			break;
		id = wants_wool(b) ? nearest_of(b, sheep, 32.0, &away) : 0;
		if (id == 0)
			id = nearest_of(b, game, 48.0, &away);

		/* (0.108) from down in a mine it saw them over its head, and no way led
		 * there: up first */
		if (id != 0 && under_ground(c) && !resting(b, "up to the game"))
		{
			const CraftClientEntity *e = g_hash_table_lookup(c->entities, GUINT_TO_POINTER(id));

			if (e != NULL && e->pos[1] > c->pos[1] + 3.0)
			{
				rest(b, "up to the game", RESTS / 2);
				climb(b, CRAFT_BRAIN_RULE_FIND_FOOD, NULL);
				break;
			}
		}
		if (id != 0)
		{
			b->hunts = 0;
			fight(b, CRAFT_BRAIN_RULE_FIND_FOOD, id, "food");
		}
		else if (s.loot)
			loot(b, CRAFT_BRAIN_RULE_FIND_FOOD, cell);
		else
			hunt(b);
		break;
	}
	case CRAFT_BRAIN_RULE_THINK:
		think(b, title, say);
		break;
	case CRAFT_BRAIN_RULE_STEP:
		follow(b, progress, there, x, z);
		break;
	case CRAFT_BRAIN_RULE_LOOT:
		loot(b, CRAFT_BRAIN_RULE_LOOT, cell);
		break;
	default:
		roam(b, CRAFT_BRAIN_RULE_ROAM);
		break;
	}
}

/* ── the tool ────────────────────────────────────────────────────────── */

static void
start(
	CraftBrain *b
){
	CraftClient *c = b->control->client;

	if (b->on)
		return;
	forget_place(b);
	b->on = TRUE;
	b->next = 0;
	if (b->judge == NULL)
	{
		g_autofree gchar *provider = craft_config_get_string(c->config, "client.brain.provider");
		g_autofree gchar *model = craft_config_get_string(c->config, "client.brain.model");
		g_autoptr(GError) error = NULL;

		g_clear_pointer(&b->no_judge, g_free);
		/* auto: Jev when there is a key for it, else the words alone */
		if (g_strcmp0(provider, "auto") == 0)
		{
			g_free(provider);
			provider = g_strdup((g_getenv("TYPESAFE_API_KEY") != NULL && *g_getenv("TYPESAFE_API_KEY") != '\0') ? "typesafe" : "none");
		}
		if (g_strcmp0(provider, "none") != 0)
			b->judge = craft_judge_new(provider, model, &error);
		if (b->judge == NULL)
			b->no_judge = g_strdup((error != NULL) ? error->message : "no decision model is set up (client.brain.provider)");
	}
	note(b, "on: %s", (b->judge != NULL) ? "a decision model reads the guide" : b->no_judge);
}

static void
stop(
	CraftBrain *b
){
	if (!b->on)
		return;
	b->on = FALSE;
	if (b->call != NULL)
		craft_control_drop(b->control, "the brain was stopped");
	note(b, "off");
}

static void
on_brain(
	LrgCommand     *command,
	LrgCommandCall *call,
	gpointer        user_data
){
	CraftControl *self = user_data;
	CraftBrain *b = self->brain;
	const gchar *what = lrg_command_call_get_string(call, "do");
	guint lines = (guint)CLAMP(lrg_command_call_get_int(call, "lines", 12), 0, KEPT_LINES);
	JsonObject *o = json_object_new();
	JsonArray *a = json_array_new();
	guint i;

	(void)command;
	if (g_strcmp0(what, "start") == 0)
		start(b);
	else if (g_strcmp0(what, "stop") == 0)
		stop(b);
	json_object_set_boolean_member(o, "on", b->on);
	json_object_set_string_member(o, "judge", (b->judge != NULL) ? "a decision model" : "its own words");
	json_object_set_int_member(o, "asked", (b->judge != NULL) ? craft_judge_get_asked(b->judge) : 0);
	if (b->doing != NULL)
		json_object_set_string_member(o, "doing", b->doing);
	json_object_set_int_member(o, "done", b->done);
	json_object_set_int_member(o, "failed", b->failed);
	for (i = (b->journal->len > lines) ? b->journal->len - lines : 0; i < b->journal->len; i++)
		json_array_add_string_element(a, g_ptr_array_index(b->journal, i));
	json_object_set_array_member(o, "journal", a);
	lrg_command_call_return_object(call, o);
}

/**
 * craft_brain_new: (skip)
 * @control: the control surface it acts through
 *
 * Returns: (transfer full): a brain, off; its tool `brain` is added
 */
CraftBrain *
craft_brain_new(
	CraftControl *control
){
	CraftBrain *b = g_new0(CraftBrain, 1);
	LrgCommand *c;

	b->control = control;
	b->study = -1;
	b->fed_node = -1;
	b->hole = G_MININT;
	b->cancellable = g_cancellable_new();
	b->known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, read_free);
	b->rests = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	b->searched = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	b->journal = g_ptr_array_new_with_free_func(g_free);
	b->trail = g_array_new(FALSE, FALSE, sizeof(gdouble));
	b->grounds = g_array_new(FALSE, FALSE, sizeof(gdouble));
	b->wrong = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	b->pit = G_MININT;
	b->rolls = 97u;
	c = craft_control_tool(control, "brain", "Lets the game play itself (do=start), stops it (do=stop), or says what it does; its journal is what it did and how that went.",
	                       0, on_brain);
	lrg_command_add_param_full(c, "do", LRG_COMMAND_PARAM_STRING, 0, "start or stop; without: only tell");
	lrg_command_add_param_full(c, "lines", LRG_COMMAND_PARAM_INT, 0, "how much of the journal (12)");
	return b;
}

/**
 * craft_brain_set_judge: (skip)
 * @b: a brain
 * @judge: (transfer none): who it asks, for tests
 */
void
craft_brain_set_judge(
	CraftBrain *b,
	CraftJudge *judge
){
	g_set_object(&b->judge, judge);
}

/**
 * craft_brain_free: (skip)
 * @b: (transfer full): a brain
 */
void
craft_brain_free(
	CraftBrain *b
){
	g_cancellable_cancel(b->cancellable);
	if (b->call != NULL)
		g_signal_handlers_disconnect_by_data(b->call, b);
	g_clear_object(&b->call);
	g_clear_object(&b->judge);
	g_object_unref(b->cancellable);
	g_hash_table_unref(b->known);
	g_hash_table_unref(b->rests);
	g_hash_table_unref(b->searched);
	g_ptr_array_unref(b->journal);
	g_free(b->work);
	g_free(b->work_out);
	g_free(b->work_tool);
	g_clear_pointer(&b->work_in, g_ptr_array_unref);
	g_free(b->no_judge);
	g_free(b->read);
	g_free(b->target);
	g_free(b->doing);
	g_free(b->kiln_item);
	g_free(b->fire_item);
	g_free(b->getting);
	g_free(b->tap);
	g_array_unref(b->trail);
	g_array_unref(b->grounds);
	g_hash_table_unref(b->wrong);
	g_free(b->wrong_for);
	g_free(b->key);
	g_free(b);
}
