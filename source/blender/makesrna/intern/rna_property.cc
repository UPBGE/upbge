/*
 * ***** BEGIN GPL LICENSE BLOCK *****
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 *
 * Contributor(s): Blender Foundation (2008).
 *
 * ***** END GPL LICENSE BLOCK *****
 */

/** \file blender/makesrna/intern/rna_property.c
 *  \ingroup RNA
 */

#include <stdlib.h>

#include "DNA_object_types.h"
#include "DNA_property_types.h"

#include "BLI_path_utils.hh"
#include "BLI_string_utils.hh"

#include "BLT_translation.hh"

#include "RNA_builder.hh"
#include "RNA_define.hh"
#include "RNA_enum_types.hh"

#include "rna_internal.hh"

#include "WM_types.hh"

using namespace blender;

namespace blender {
static const EnumPropertyItem rna_enum_gameproperty_type_items_data[] = {
    {GPROP_BOOL, "BOOL", 0, "Boolean", "Boolean Property"},
    {GPROP_INT, "INT", 0, "Integer", "Integer Property"},
    {GPROP_FLOAT, "FLOAT", 0, "Float", "Floating-Point Property"},
    {GPROP_STRING, "STRING", 0, "String", "String Property"},
    {GPROP_TIME, "TIMER", 0, "Timer", "Timer Property"},
    {0, nullptr, 0, nullptr, nullptr}};
const Span<EnumPropertyItem> rna_enum_gameproperty_type_items =
    Span<EnumPropertyItem>(rna_enum_gameproperty_type_items_data).drop_back(1);
}  // namespace blender


#ifdef RNA_RUNTIME

#  include "BKE_property.hh"

static StructRNA *rna_GameProperty_refine(struct PointerRNA *ptr)
{
  bProperty *property = (bProperty *)ptr->data;

  switch (property->type) {
    case GPROP_BOOL:
      return RNA_GameBooleanProperty;
    case GPROP_INT:
      return RNA_GameIntProperty;
    case GPROP_FLOAT:
      return RNA_GameFloatProperty;
    case GPROP_STRING:
      return RNA_GameStringProperty;
    case GPROP_TIME:
      return RNA_GameTimerProperty;
    default:
      return RNA_GameProperty;
  }
}

/* for both float and timer */
static float rna_GameFloatProperty_value_get(PointerRNA *ptr)
{
  bProperty *prop = (bProperty *)(ptr->data);
  return *(float *)(&prop->data);
}

static void rna_GameFloatProperty_value_set(PointerRNA *ptr, float value)
{
  bProperty *prop = (bProperty *)(ptr->data);
  CLAMP(value, -FLT_MAX, FLT_MAX);
  *(float *)(&prop->data) = value;
}

static void rna_GameProperty_type_set(PointerRNA *ptr, int value)
{
  bProperty *prop = (bProperty *)(ptr->data);

  if (prop->type != value) {
    prop->type = value;
    BKE_bproperty_init(prop);
  }
}

static void rna_GameProperty_name_set(PointerRNA *ptr, const char *value)
{
  Object *ob = (Object *)ptr->owner_id;
  bProperty *prop = (bProperty *)ptr->data;
  BLI_strncpy_utf8(prop->name, value, sizeof(prop->name));

  BLI_uniquename(
      &ob->prop, prop, DATA_("Property"), '.', offsetof(bProperty, name), sizeof(prop->name));
}

static void rna_GameStringProperty_value_get(PointerRNA *ptr, char *value)
{
  bProperty *prop = (bProperty *)ptr->data;
  if (prop->poin) {
    strcpy(value, (const char *)prop->poin);
  }
  else {
    value[0] = '\0';
  }
}

static int rna_GameStringProperty_value_length(PointerRNA *ptr)
{
  bProperty *prop = (bProperty *)ptr->data;

  if (prop->poin) {
    return strlen((const char *)prop->poin);
  }
  else {
    return 0;
  }
}

static void rna_GameStringProperty_value_set(PointerRNA *ptr, const char *value)
{
  bProperty *prop = (bProperty *)ptr->data;

  if (prop->poin) {
    MEM_delete_void(prop->poin);
  }

  if (value[0]) {
    prop->poin = BLI_strdup(value);
  }
  else {
    prop->poin = nullptr;
  }
}

#else

namespace blender {

void RNA_def_gameproperty(BlenderRNA *brna)
{

  /* Base Struct for GameProperty */
  rna::StructBuilder srna = rna::add_struct(brna, "GameProperty", static_cast<const char *>(nullptr))
      .label("Game Property").description("Game engine user defined object property")
      .sdna("bProperty")
      .refine_func("rna_GameProperty_refine");

  srna.add_string("name")
      .label("Name").description("Available as GameObject attributes in the game engine's python API")
      .name_property()
      .funcs(nullptr, nullptr, "rna_GameProperty_name_set")
      .update(NC_LOGIC);

  srna.add_enum("type")
      .items(rna_enum_gameproperty_type_items)
      .label("Type").description("")
      .funcs(nullptr, "rna_GameProperty_type_set", nullptr)
      .update(NC_LOGIC);

  srna.add_bool("show_debug")
      .sdna("flag", PROP_DEBUG)
      .label("Debug").description("Print debug information for this property")
      .update(NC_LOGIC);

  /* GameBooleanProperty */
  srna = rna::add_struct(brna, "GameBooleanProperty", "GameProperty")
      .label("Game Boolean Property").description("Game engine user defined Boolean property")
      .sdna("bProperty");

  srna.add_bool("value")
      .sdna("data", 1)
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* GameIntProperty */
  srna = rna::add_struct(brna, "GameIntProperty", "GameProperty")
      .label("Game Integer Property").description("Game engine user defined integer number property")
      .sdna("bProperty");

  srna.add_int("value")
      .sdna("data")
      .label("Value").description("Property value")
      .range(-INT_MAX, INT_MAX)
      .update(NC_LOGIC);

  /* GameFloatProperty */
  srna = rna::add_struct(brna, "GameFloatProperty", "GameProperty")
      .label("Game Float Property").description("Game engine user defined floating point number property")
      .sdna("bProperty");

  srna.add_float("value")
  /* .sdna("data"); */
      .label("Value").description("Property value")
      .range(-FLT_MAX, FLT_MAX)
      .funcs("rna_GameFloatProperty_value_get", "rna_GameFloatProperty_value_set", nullptr)
      .update(NC_LOGIC);

  /* GameTimerProperty */
  srna = rna::add_struct(brna, "GameTimerProperty", "GameProperty")
      .label("Game Timer Property").description("Game engine user defined timer property")
      .sdna("bProperty");

  srna.add_float("value")
  /* .sdna("data"); */
      .label("Value").description("Property value")
      .range(-FLT_MAX, FLT_MAX)
      .funcs("rna_GameFloatProperty_value_get", "rna_GameFloatProperty_value_set", nullptr)
      .update(NC_LOGIC);

  /* GameStringProperty */
  srna = rna::add_struct(brna, "GameStringProperty", "GameProperty")
      .label("Game String Property").description("Game engine user defined text string property")
      .sdna("bProperty");

  srna.add_string("value")
      .sdna("poin")
      .maxlength(MAX_PROPSTRING)
      .funcs("rna_GameStringProperty_value_get", "rna_GameStringProperty_value_length", "rna_GameStringProperty_value_set")
      .label("Value").description("Property value")
      .update(NC_LOGIC);
}

}  // namespace blender

#endif
