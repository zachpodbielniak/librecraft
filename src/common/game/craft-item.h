/* craft-item.h - items, stacks and the item registry
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_ITEM_H
#define CRAFT_ITEM_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <libregnum.h>

G_BEGIN_DECLS

/**
 * CRAFT_ITEM_NONE:
 *
 * The empty item id: an empty slot.
 */
#define CRAFT_ITEM_NONE (0)

/**
 * CraftItemKind:
 * @CRAFT_ITEM_KIND_BLOCK: places a block
 * @CRAFT_ITEM_KIND_MATERIAL: an ingredient
 * @CRAFT_ITEM_KIND_TOOL: mines faster or hits harder; wears out
 * @CRAFT_ITEM_KIND_FOOD: eaten to restore hunger
 *
 * What an item is for.
 */
typedef enum
{
	CRAFT_ITEM_KIND_BLOCK,
	CRAFT_ITEM_KIND_MATERIAL,
	CRAFT_ITEM_KIND_TOOL,
	CRAFT_ITEM_KIND_FOOD
} CraftItemKind;

GType
craft_item_kind_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_ITEM_KIND (craft_item_kind_get_type())

/**
 * CraftToolType:
 * @CRAFT_TOOL_NONE: not a tool (or a tool no block needs, like flint and steel)
 * @CRAFT_TOOL_PICKAXE: stone, ores, metal
 * @CRAFT_TOOL_AXE: wood
 * @CRAFT_TOOL_SHOVEL: dirt, sand, gravel, snow
 * @CRAFT_TOOL_SWORD: fighting
 * @CRAFT_TOOL_HOE: tilling dirt and grass into farmland (since 0.15)
 *
 * Which blocks a tool is good for.
 */
typedef enum
{
	CRAFT_TOOL_NONE,
	CRAFT_TOOL_PICKAXE,
	CRAFT_TOOL_AXE,
	CRAFT_TOOL_SHOVEL,
	CRAFT_TOOL_SWORD,
	CRAFT_TOOL_HOE
} CraftToolType;

GType
craft_tool_type_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_TOOL_TYPE (craft_tool_type_get_type())

/**
 * CraftItemDef:
 * @id: the item id (position in the registry; 0 is no item)
 * @name: the unique name ("stone", "wooden_pickaxe")
 * @kind: a #CraftItemKind
 * @max_stack: the largest stack
 * @block: the block it places (block items), else 0
 * @tool: a #CraftToolType
 * @tier: tool tier (0 hand, 1 wood, 2 stone, 3 copper, 4 iron, 5 steel)
 * @speed: mining speed on suited blocks
 * @durability: uses before it breaks (0: never)
 * @damage: attack damage
 * @food: hunger restored when eaten
 * @saturation: (0.42) how long a meal keeps hunger away: points of
 *   saturation it gives, used up before food (defaults to half its food)
 * @heal: (0.56) health a use restores (medicine: bandages, first aid
 *   kits), 0 when it does not heal
 * @glow: (0.95) the light it gives all round in either hand, as a block's
 *   emission (0..15); a block that shines when set down has that
 * @beam: (0.95) how many blocks its beam reaches in either hand (a
 *   flashlight), 0 for none
 * @color: (array fixed-size=4): an RGBA colour for icons
 * @icon: index into the item icon atlas (`data/textures/items.png`), or -1
 *   for none (block items draw their block's tiles instead)
 *
 * An immutable item definition, shared by reference (copying refs).
 */
typedef struct
{
	guint16        id;
	gchar         *name;
	CraftItemKind  kind;
	guint          max_stack;
	guint16        block;
	CraftToolType  tool;
	guint          tier;
	gdouble        speed;
	guint          durability;
	gdouble        damage;
	guint          food;
	guint8         color[4];
	gint           icon;
	gdouble        saturation;
	gdouble        heal;        /* (0.56) health a use restores (medicine), 0 for none */
	guint          glow;        /* (0.95) blocks it lights up all round while held, 0 for none */
	guint          beam;        /* (0.95) blocks its beam reaches while held, 0 for none */

	/*< private >*/
	gint           ref_count;
} CraftItemDef;

GType
craft_item_def_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_ITEM_DEF (craft_item_def_get_type())

CraftItemDef *
craft_item_def_ref(
	CraftItemDef *def
);

void
craft_item_def_unref(
	CraftItemDef *def
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CraftItemDef, craft_item_def_unref)

/**
 * CraftItemStack:
 * @item: the item id, %CRAFT_ITEM_NONE for an empty slot
 * @count: how many (0 when empty)
 * @damage: wear on a tool
 * @data: a word whose meaning belongs to the item: the id of a disk,
 *   pocket computer or robot, a gun's loaded rounds, a case's reloads
 *   (0 for most items)
 *
 * A stack of items: a plain value, copied freely.  Stacks merge only
 * when their item, damage and data are all equal
 * (craft_item_stack_can_merge()).
 */
typedef struct
{
	guint16 item;
	guint16 count;
	guint16 damage;
	guint32 data;
} CraftItemStack;

/**
 * CRAFT_ITEM_STACK_VARIANT:
 *
 * The GVariant type string of one stack on the wire and in saves:
 * item, count, damage, data.  Readers also accept the older `(qqq)`
 * (format 16 and before, data 0): see craft_item_stacks_normalise().
 */
#define CRAFT_ITEM_STACK_VARIANT "(qqqu)"

/**
 * CRAFT_ITEM_STACKS_VARIANT:
 *
 * An array of %CRAFT_ITEM_STACK_VARIANT.
 */
#define CRAFT_ITEM_STACKS_VARIANT "a(qqqu)"

GType
craft_item_stack_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_ITEM_STACK (craft_item_stack_get_type())

CraftItemStack *
craft_item_stack_copy(
	const CraftItemStack *stack
);

void
craft_item_stack_free(
	CraftItemStack *stack
);

gboolean
craft_item_stack_is_empty(
	const CraftItemStack *stack
);

void
craft_item_stack_clear(
	CraftItemStack *stack
);

gboolean
craft_item_stack_can_merge(
	const CraftItemStack *a,
	const CraftItemStack *b
);

GVariant *
craft_item_stack_to_variant(
	const CraftItemStack *stack
);

gboolean
craft_item_stack_from_variant(
	GVariant       *variant,
	CraftItemStack *out
);

GVariant *
craft_item_stacks_normalise(
	GVariant *variant
);

GVariant *
craft_item_stacks_lookup(
	GVariant    *dict,
	const gchar *key
);

#define CRAFT_TYPE_ITEM_REGISTRY (craft_item_registry_get_type())
G_DECLARE_FINAL_TYPE(CraftItemRegistry, craft_item_registry, CRAFT, ITEM_REGISTRY, GObject)

CraftItemRegistry *
craft_item_registry_load(
	LrgVoxelBlockRegistry  *blocks,
	const gchar            *data_dir,
	GError                **error
);

guint
craft_item_registry_get_count(
	CraftItemRegistry *self
);

const CraftItemDef *
craft_item_registry_get(
	CraftItemRegistry *self,
	guint16            id
);

guint16
craft_item_registry_lookup(
	CraftItemRegistry *self,
	const gchar       *name
);

const CraftItemDef *
craft_item_registry_cooked(
	CraftItemRegistry  *self,
	const CraftItemDef *raw
);

guint16
craft_item_registry_for_block(
	CraftItemRegistry *self,
	guint16            block
);

gchar **
craft_item_registry_get_names(
	CraftItemRegistry *self
);

GVariant *
craft_item_registry_name_state_items(
	CraftItemRegistry *self,
	GVariant          *state
);

GVariant *
craft_item_registry_resolve_state_items(
	CraftItemRegistry *self,
	GVariant          *state
);

G_END_DECLS

#endif /* CRAFT_ITEM_H */
