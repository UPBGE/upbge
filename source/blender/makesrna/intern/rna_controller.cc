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

/** \file blender/makesrna/intern/rna_controller.c
 *  \ingroup RNA
 */

#include <stdlib.h>

#include "DNA_controller_types.h"
#include "DNA_object_types.h"

#include "BLI_string_utils.hh"
#include "BLI_utildefines.hh"

#include "BLT_translation.hh"

#include "RNA_builder.hh"
#include "RNA_define.hh"
#include "RNA_enum_types.hh"

#include "rna_internal.hh"

#include "WM_types.hh"

using namespace blender;

namespace blender {
static const EnumPropertyItem rna_enum_controller_type_items_data[] = {
    {CONT_LOGIC_AND, "LOGIC_AND", 0, "And", "Logic And"},
    {CONT_LOGIC_OR, "LOGIC_OR", 0, "Or", "Logic Or"},
    {CONT_LOGIC_NAND, "LOGIC_NAND", 0, "Nand", "Logic Nand"},
    {CONT_LOGIC_NOR, "LOGIC_NOR", 0, "Nor", "Logic Nor"},
    {CONT_LOGIC_XOR, "LOGIC_XOR", 0, "Xor", "Logic Xor"},
    {CONT_LOGIC_XNOR, "LOGIC_XNOR", 0, "Xnor", "Logic Xnor"},
    {CONT_EXPRESSION, "EXPRESSION", 0, "Expression", ""},
    {CONT_PYTHON, "PYTHON", 0, "Python", ""},
    {0, nullptr, 0, nullptr, nullptr}};
const Span<EnumPropertyItem> rna_enum_controller_type_items =
    Span<EnumPropertyItem>(rna_enum_controller_type_items_data).drop_back(1);
}  // namespace blender

#ifdef RNA_RUNTIME

#  include "BKE_sca.hh"
#  include "DNA_actuator_types.h"

static StructRNA *rna_Controller_refine(struct PointerRNA *ptr)
{
  bController *controller = (bController *)ptr->data;

  switch (controller->type) {
    case CONT_LOGIC_AND:
      return RNA_AndController;
    case CONT_LOGIC_OR:
      return RNA_OrController;
    case CONT_LOGIC_NAND:
      return RNA_NandController;
    case CONT_LOGIC_NOR:
      return RNA_NorController;
    case CONT_LOGIC_XOR:
      return RNA_XorController;
    case CONT_LOGIC_XNOR:
      return RNA_XnorController;
    case CONT_EXPRESSION:
      return RNA_ExpressionController;
    case CONT_PYTHON:
      return RNA_PythonController;
    default:
      return RNA_Controller;
  }
}

static void rna_Constroller_name_set(PointerRNA *ptr, const char *value)
{
  Object *ob = (Object *)ptr->owner_id;
  bController *cont = (bController *)ptr->data;
  BLI_strncpy_utf8(cont->name, value, sizeof(cont->name));
  BLI_uniquename(&ob->controllers,
                 cont,
                 DATA_("Controller"),
                 '.',
                 offsetof(bController, name),
                 sizeof(cont->name));
}

static void rna_Controller_type_set(struct PointerRNA *ptr, int value)
{
  bController *cont = (bController *)ptr->data;

  if (value != cont->type) {
    cont->type = value;
    BKE_sca_init_controller(cont);
  }
}

static void rna_Controller_mode_set(struct PointerRNA *ptr, int value)
{
  bController *cont = (bController *)ptr->data;
  bPythonCont *pycon = (bPythonCont *)cont->data;

  /* if mode changed and previous mode were Script */
  if (value != pycon->mode && pycon->mode == CONT_PY_SCRIPT) {
    /* clear script to avoid it to get linked with the controller */
    pycon->text = nullptr;
  }
  pycon->mode = value;
}

static int rna_Controller_state_number_get(struct PointerRNA *ptr)
{
  bController *cont = (bController *)ptr->data;
  int bit;

  for (bit = 0; bit < 32; bit++) {
    if (cont->state_mask & (1u << bit))
      return bit + 1;
  }
  return 0;
}

static void rna_Controller_state_number_set(struct PointerRNA *ptr, const int value)
{
  bController *cont = (bController *)ptr->data;
  if (value < 1 || value > OB_MAX_STATES)
    return;

  cont->state_mask = (1 << (value - 1));
}

static void rna_Controller_actuators_begin(CollectionPropertyIterator *iter, PointerRNA *ptr)
{
  bController *cont = (bController *)ptr->data;
  rna_iterator_array_begin(iter, ptr, cont->links, sizeof(bActuator *), (int)cont->totlinks, 0, nullptr);
}

static int rna_Controller_actuators_length(PointerRNA *ptr)
{
  bController *cont = (bController *)ptr->data;
  return (int)cont->totlinks;
}

#else

namespace blender {

void RNA_def_controller(BlenderRNA *brna)
{
  static const EnumPropertyItem python_controller_modes[] = {
      {CONT_PY_SCRIPT, "SCRIPT", 0, "Script", ""},
      {CONT_PY_MODULE, "MODULE", 0, "Module", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "Controller", static_cast<const char *>(nullptr));
  srna.sdna("bController")
      .refine_func("rna_Controller_refine")
      .label("Controller")
      .description(
          "Game engine logic brick to process events, connecting sensors to actuators");

  RNA_api_controller(srna);

  srna.add_string("name")
      .funcs(nullptr, nullptr, "rna_Constroller_name_set")
      .label("Name")
      .description("")
      .update(NC_LOGIC)
      .name_property();

  srna.add_enum("type")
      .items(rna_enum_controller_type_items)
      .animatable(false)
      .funcs(nullptr, "rna_Controller_type_set")
      .label("Type")
      .description("")
      .update(NC_LOGIC);

  srna.add_bool("show_expanded")
      .sdna("flag", CONT_SHOW)
      .label("Expanded")
      .description("Set controller expanded in the user interface")
      .icon(ICON_TRIA_RIGHT, 1)
      .update(NC_LOGIC);

  srna.add_bool("active")
      .sdna_negative("flag", CONT_DEACTIVATE)
      .label("Active")
      .description("Set the active state of the controller")
      .update(NC_LOGIC);

  srna.add_bool("use_priority")
      .sdna("flag", CONT_PRIO)
      .label("Priority")
      .description(
          "Mark controller for execution before all non-marked controllers (good for startup "
          "scripts)")
      .icon(ICON_BOOKMARKS, 1)
      .update(NC_LOGIC);

  srna.add_collection("actuators")
      .sdna("links")
      .struct_type("Actuator")
      .label("Actuators")
      .description("The list containing the actuators connected to the controller")
      .funcs("rna_Controller_actuators_begin",
             "rna_iterator_array_next",
             "rna_iterator_array_end",
             "rna_iterator_array_dereference_get",
             "rna_Controller_actuators_length");

  /* Number of the state */
  srna.add_int("states", PROP_UNSIGNED)
      .sdna("state_mask")
      .range(1, OB_MAX_STATES)
      .label("")
      .description("Set Controller state index (1 to 30)")
      .funcs("rna_Controller_state_number_get", "rna_Controller_state_number_set")
      .update(NC_LOGIC);

  /* Expression Controller */
  rna::StructBuilder expr_srna = rna::add_struct(brna, "ExpressionController", "Controller");
  expr_srna.sdna_from("bExpressionCont", "data")
      .label("Expression Controller")
      .description(
          "Controller passing on events based on the evaluation of an expression");

  expr_srna.add_string("expression")
      .sdna("str")
      .label("Expression")
      .description("")
      .update(NC_LOGIC);

  /* Python Controller */
  rna::StructBuilder py_srna = rna::add_struct(brna, "PythonController", "Controller");
  py_srna.sdna_from("bPythonCont", "data")
      .label("Python Controller")
      .description("Controller executing a python script");

  py_srna.add_enum("mode")
      .items(python_controller_modes)
      .funcs(nullptr, "rna_Controller_mode_set")
      .label("Execution Method")
      .description("Python script type (textblock or module - faster)")
      .update(NC_LOGIC);

  py_srna.add_pointer("text")
      .struct_type("Text")
      .editable()
      .label("Text")
      .description("Text data-block with the python script")
      .update(NC_LOGIC);

  py_srna.add_string("module")
      .label("Module")
      .description(
          "Module name and function to run, e.g. \"someModule.main\" (internal texts and external "
          "python files can be used)")
      .update(NC_LOGIC);

  py_srna.add_bool("use_debug")
      .sdna("flag", CONT_PY_DEBUG)
      .label("D")
      .description(
          "Continuously reload the module from disk for editing external modules without "
          "restarting")
      .update(NC_LOGIC);

  /* Other Controllers */
  rna::add_struct(brna, "AndController", "Controller")
      .label("And Controller")
      .description("Controller passing on events based on a logical AND operation");

  rna::add_struct(brna, "OrController", "Controller")
      .label("Or Controller")
      .description("Controller passing on events based on a logical OR operation");

  rna::add_struct(brna, "NorController", "Controller")
      .label("Nor Controller")
      .description("Controller passing on events based on a logical NOR operation");

  rna::add_struct(brna, "NandController", "Controller")
      .label("Nand Controller")
      .description("Controller passing on events based on a logical NAND operation");

  rna::add_struct(brna, "XorController", "Controller")
      .label("Xor Controller")
      .description("Controller passing on events based on a logical XOR operation");

  rna::add_struct(brna, "XnorController", "Controller")
      .label("Xnor Controller")
      .description("Controller passing on events based on a logical XNOR operation");
}

}  // namespace blender

#endif
