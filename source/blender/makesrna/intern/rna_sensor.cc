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

/** \file blender/makesrna/intern/rna_sensor.c
 *  \ingroup RNA
 */

#include <stdlib.h>

#include "DNA_constraint_types.h"
#include "DNA_object_types.h"
#include "DNA_sensor_types.h"

#include "BLI_math_rotation.hh"
#include "BLI_string_utils.hh"
#include "BLI_utildefines.hh"

#include "BLT_translation.hh"

#include "RNA_access.hh"
#include "RNA_builder.hh"
#include "RNA_define.hh"
#include "RNA_enum_types.hh"

#include "rna_internal.hh"

#include "WM_types.hh"

namespace blender {

/* Always keep in alphabetical order */
static const EnumPropertyItem sensor_type_items[] = {
    {SENS_ACTUATOR, "ACTUATOR", 0, "Actuator", ""},
    {SENS_ALWAYS, "ALWAYS", 0, "Always", ""},
    {SENS_ARMATURE, "ARMATURE", 0, "Armature", ""},
    {SENS_COLLISION, "COLLISION", 0, "Collision", ""},
    {SENS_DELAY, "DELAY", 0, "Delay", ""},
    {SENS_JOYSTICK, "JOYSTICK", 0, "Joystick", ""},
    {SENS_KEYBOARD, "KEYBOARD", 0, "Keyboard", ""},
    {SENS_MESSAGE, "MESSAGE", 0, "Message", ""},
    {SENS_MOUSE, "MOUSE", 0, "Mouse", ""},
    {SENS_MOVEMENT, "MOVEMENT", 0, "Movement", ""},
    {SENS_NEAR, "NEAR", 0, "Near", ""},
    {SENS_PROPERTY, "PROPERTY", 0, "Property", ""},
    {SENS_RADAR, "RADAR", 0, "Radar", ""},
    {SENS_RANDOM, "RANDOM", 0, "Random", ""},
    {SENS_RAY, "RAY", 0, "Ray", ""},
    {0, nullptr, 0, nullptr, nullptr}};

}  // namespace blender

#ifdef RNA_RUNTIME

#  include "BKE_sca.hh"
#  include "DNA_controller_types.h"

namespace blender {

static StructRNA *rna_Sensor_refine(struct PointerRNA *ptr)
{
  bSensor *sensor = (bSensor *)ptr->data;

  switch (sensor->type) {
    case SENS_ALWAYS:
      return RNA_AlwaysSensor;
    case SENS_NEAR:
      return RNA_NearSensor;
    case SENS_KEYBOARD:
      return RNA_KeyboardSensor;
    case SENS_PROPERTY:
      return RNA_PropertySensor;
    case SENS_ARMATURE:
      return RNA_ArmatureSensor;
    case SENS_MOUSE:
      return RNA_MouseSensor;
    case SENS_COLLISION:
      return RNA_CollisionSensor;
    case SENS_RADAR:
      return RNA_RadarSensor;
    case SENS_RANDOM:
      return RNA_RandomSensor;
    case SENS_RAY:
      return RNA_RaySensor;
    case SENS_MOVEMENT:
      return RNA_MovementSensor;
    case SENS_MESSAGE:
      return RNA_MessageSensor;
    case SENS_JOYSTICK:
      return RNA_JoystickSensor;
    case SENS_ACTUATOR:
      return RNA_ActuatorSensor;
    case SENS_DELAY:
      return RNA_DelaySensor;
    default:
      return RNA_Sensor;
  }
}

static void rna_Sensor_name_set(PointerRNA *ptr, const char *value)
{
  Object *ob = (Object *)ptr->owner_id;
  bSensor *sens = (bSensor *)ptr->data;
  BLI_strncpy_utf8(sens->name, value, sizeof(sens->name));
  BLI_uniquename(
      &ob->sensors, sens, DATA_("Sensor"), '.', offsetof(bSensor, name), sizeof(sens->name));
}

static void rna_Sensor_type_set(struct PointerRNA *ptr, int value)
{
  bSensor *sens = (bSensor *)ptr->data;
  if (value != sens->type) {
    sens->type = value;
    BKE_sca_init_sensor(sens);
  }
}

/* Always keep in alphabetical order */

static void rna_Sensor_controllers_begin(CollectionPropertyIterator *iter, PointerRNA *ptr)
{
  bSensor *sens = (bSensor *)ptr->data;
  rna_iterator_array_begin(iter, ptr, sens->links, sizeof(bController *), (int)sens->totlinks, 0, nullptr);
}

static int rna_Sensor_controllers_length(PointerRNA *ptr)
{
  bSensor *sens = (bSensor *)ptr->data;
  return (int)sens->totlinks;
}

Span<EnumPropertyItem> rna_Sensor_type_itemf(bContext *C,
                                              PointerRNA *ptr,
                                              PropertyRNA */*prop*/,
                                              Vector<EnumPropertyItem> &r_items)
{
  Object *ob = nullptr;

  if (ptr->type == RNA_Sensor || RNA_struct_is_a(ptr->type, RNA_Sensor)) {
    ob = (Object *)ptr->owner_id;
  }
  else {
    /* can't use ob from ptr->owner_id because that enum is also used by operators */
    ob = CTX_data_active_object(C);
  }

  /* Keep the RNA items in alphabetic order */
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_ACTUATOR);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_ALWAYS);

  if (ob != nullptr) {
    if (ob->type == OB_ARMATURE) {
      RNA_enum_items_add_value(r_items, sensor_type_items, SENS_ARMATURE);
    }
  }
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_COLLISION);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_DELAY);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_JOYSTICK);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_KEYBOARD);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_MESSAGE);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_MOUSE);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_MOVEMENT);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_NEAR);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_PROPERTY);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_RADAR);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_RANDOM);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_RAY);
  RNA_enum_items_add_value(r_items, sensor_type_items, SENS_TOUCH);

  return r_items;
}

static void rna_Sensor_keyboard_key_set(struct PointerRNA *ptr, int value)
{
  bSensor *sens = (bSensor *)ptr->data;
  bKeyboardSensor *ks = (bKeyboardSensor *)sens->data;

  if (ISKEYBOARD(value))
    ks->key = value;
  else
    ks->key = 0;
}

static void rna_Sensor_keyboard_modifier_set(struct PointerRNA *ptr, int value)
{
  bSensor *sens = (bSensor *)ptr->data;
  bKeyboardSensor *ks = (bKeyboardSensor *)sens->data;

  if (ISKEYBOARD(value))
    ks->qual = value;
  else
    ks->qual = 0;
}

static void rna_Sensor_keyboard_modifier2_set(struct PointerRNA *ptr, int value)
{
  bSensor *sens = (bSensor *)ptr->data;
  bKeyboardSensor *ks = (bKeyboardSensor *)sens->data;

  if (ISKEYBOARD(value))
    ks->qual2 = value;
  else
    ks->qual2 = 0;
}

static void rna_Sensor_tap_set(struct PointerRNA *ptr, bool value)
{
  bSensor *sens = (bSensor *)ptr->data;

  sens->tap = value;
  if (sens->tap == 1)
    sens->level = 0;
}

static void rna_Sensor_level_set(struct PointerRNA *ptr, bool value)
{
  bSensor *sens = (bSensor *)ptr->data;

  sens->level = value;
  if (sens->level == 1)
    sens->tap = 0;
}

static void rna_Sensor_Armature_update(Main */*bmain*/, Scene */*scene*/, PointerRNA *ptr)
{
  bSensor *sens = (bSensor *)ptr->data;
  bArmatureSensor *as = (bArmatureSensor *)sens->data;
  Object *ob = (Object *)ptr->owner_id;

  char *posechannel = as->posechannel;
  char *constraint = as->constraint;

  /* check that bone exist in the active object */
  if (ob->type == OB_ARMATURE && ob->pose) {
    bPoseChannel *pchan;
    bPose *pose = ob->pose;
    for (pchan = pose->chanbase.first(); pchan; pchan = pchan->next) {
      if (STREQ(pchan->name, posechannel)) {
        /* found it, now look for constraint channel */
        bConstraint *con;
        for (con = pchan->constraints.first(); con; con = con->next) {
          if (STREQ(con->name, constraint)) {
            /* found it, all ok */
            return;
          }
        }
        /* didn't find constraint, make empty */
        constraint[0] = 0;
        return;
      }
    }
  }
  /* didn't find any */
    posechannel[0] = 0;
    constraint[0] = 0;
  }

}  // namespace blender

#else
  
namespace blender {

static void rna_def_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "Sensor", static_cast<const char *>(nullptr))
      .label("Sensor").description("Game engine logic brick to detect events")
      .sdna("bSensor")
      .refine_func("rna_Sensor_refine");

  srna.add_string("name")
      .label("Name").description("Sensor name")
      .funcs(nullptr, nullptr, "rna_Sensor_name_set")
      .name_property()
      .update(NC_LOGIC);

  srna.add_enum("type")
      .animatable(false)
      .items(sensor_type_items)
      .funcs(nullptr, "rna_Sensor_type_set", "rna_Sensor_type_itemf")
      .label("Type").description("")
      .update(NC_LOGIC);

  srna.add_bool("pin")
      .sdna("flag", SENS_PIN)
      .label("Pinned").description("Display when not linked to a visible states controller")
      .icon(ICON_UNPINNED, 1)
      .update(NC_LOGIC);

  srna.add_bool("active")
      .sdna_negative("flag", SENS_DEACTIVATE)
      .label("Active").description("Set active state of the sensor")
      .update(NC_LOGIC);

  srna.add_bool("show_expanded")
      .sdna("flag", SENS_SHOW)
      .label("Expanded").description("Set sensor expanded in the user interface")
      .icon(ICON_TRIA_RIGHT, 1)
      .update(NC_LOGIC);

  srna.add_bool("invert")
      .label("Invert Output").description("Invert the level(output) of this sensor")
      .update(NC_LOGIC);

  srna.add_bool("use_level")
      .sdna("level", 1)
      .label("Level").description("Level detector, trigger controllers of new states "
                           "(only applicable upon logic state transition)")
      .funcs(nullptr, "rna_Sensor_level_set")
      .update(NC_LOGIC);

  srna.add_bool("use_pulse_true_level")
      .sdna("pulse", SENS_PULSE_REPEAT)
      .label("Pulse True Level").description("Activate TRUE level triggering (pulse mode)")
      .update(NC_LOGIC);

  srna.add_bool("use_pulse_false_level")
      .sdna("pulse", SENS_NEG_PULSE_MODE)
      .label("Pulse False Level").description("Activate FALSE level triggering (pulse mode)")
      .update(NC_LOGIC);

  srna.add_int("tick_skip")
      .sdna("freq")
      .label("Skip").description("Number of logic ticks skipped between 2 active pulses "
      "(0 = pulse every logic tick, 1 = skip 1 logic tick between pulses, etc.)")
      .range(0, 10000)
      .update(NC_LOGIC);

  srna.add_bool("use_tap")
      .sdna("tap", 1)
      .funcs(nullptr, "rna_Sensor_tap_set")
      .label("Tap").description("Trigger controllers only for an instant, even while the sensor remains true")
      .update(NC_LOGIC);

  srna.add_collection("controllers")
      .sdna("links")
      .struct_type("Controller")
      .label("Controllers").description("The list containing the controllers connected to the sensor")
      .funcs("rna_Sensor_controllers_begin", "rna_iterator_array_next", "rna_iterator_array_end", "rna_iterator_array_dereference_get", "rna_Sensor_controllers_length", nullptr, nullptr, nullptr);

  RNA_api_sensor(srna);
}

static void rna_def_always_sensor(BlenderRNA *brna)
{
  rna::StructBuilder srna = rna::add_struct(brna, "AlwaysSensor", "Sensor")
      .label("Always Sensor").description("Sensor to generate continuous pulses");
}

static void rna_def_near_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "NearSensor", "Sensor")
      .label("Near Sensor").description("Sensor to detect nearby objects")
      .sdna_from("bNearSensor", "data");

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("Only look for objects with this property (blank = all objects)")
      .update(NC_LOGIC);

  srna.add_float("distance")
      .sdna("dist")
      .label("Distance").description("Trigger distance")
      .range(0.0f, 10000.0f)
      .update(NC_LOGIC);

  srna.add_float("reset_distance")
      .sdna("resetdist")
      .label("Reset Distance").description("The distance where the sensor forgets the actor")
      .range(0.0f, 10000.0f)
      .update(NC_LOGIC);
}

static void rna_def_mouse_sensor(BlenderRNA *brna)
{

  static const EnumPropertyItem mouse_event_items[] = {
      {BL_SENS_MOUSE_LEFT_BUTTON, "LEFTCLICK", 0, "Left Button", ""},
      {BL_SENS_MOUSE_MIDDLE_BUTTON, "MIDDLECLICK", 0, "Middle Button", ""},
      {BL_SENS_MOUSE_RIGHT_BUTTON, "RIGHTCLICK", 0, "Right Button", ""},
      {BL_SENS_MOUSE_BUTTON4, "BUTTON4CLICK", 0, "Button 4", ""},
      {BL_SENS_MOUSE_BUTTON5, "BUTTON5CLICK", 0, "Button 5", ""},
      {BL_SENS_MOUSE_BUTTON6, "BUTTON6CLICK", 0, "Button 6", ""},
      {BL_SENS_MOUSE_BUTTON7, "BUTTON7CLICK", 0, "Button 7", ""},
      {BL_SENS_MOUSE_WHEEL_UP, "WHEELUP", 0, "Wheel Up", ""},
      {BL_SENS_MOUSE_WHEEL_DOWN, "WHEELDOWN", 0, "Wheel Down", ""},
      {BL_SENS_MOUSE_MOVEMENT, "MOVEMENT", 0, "Movement", ""},
      {BL_SENS_MOUSE_MOUSEOVER, "MOUSEOVER", 0, "Mouse Over", ""},
      {BL_SENS_MOUSE_MOUSEOVER_ANY, "MOUSEOVERANY", 0, "Mouse Over Any", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_mouse_type_items[] = {
      {SENS_COLLISION_PROPERTY,
       "PROPERTY",
       ICON_ACTION,
       "Property",
       "Use a property for ray intersections"},  // CHOOSE BETTER ICON
      {SENS_COLLISION_MATERIAL,
       "MATERIAL",
       ICON_MATERIAL_DATA,
       "Material",
       "Use a material for ray intersections"},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "MouseSensor", "Sensor")
      .label("Mouse Sensor").description("Sensor to detect mouse events")
      .sdna_from("bMouseSensor", "data");

  srna.add_enum("mouse_event")
      .sdna("type")
      .items(mouse_event_items)
      .label("Mouse Event").description("Type of event this mouse sensor should trigger on")
      .update(NC_LOGIC);

  srna.add_bool("use_pulse")
      .sdna("flag", SENS_MOUSE_FOCUS_PULSE)
      .label("Pulse").description("Moving the mouse over a different object generates a pulse")
      .update(NC_LOGIC);

  srna.add_enum("use_material")
      .sdna_bitflag("mode")
      .items(prop_mouse_type_items)
      .label("M/P").description("Toggle collision on material or property")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("propname")
      .label("Property").description("Only look for objects with this property (blank = all objects)")
      .update(NC_LOGIC);

  srna.add_string("material")
      .sdna("matname")
      .label("Material").description("Only look for objects with this material (blank = all objects)")
      .update(NC_LOGIC);

  srna.add_bool("use_x_ray")
      .sdna("flag", SENS_RAY_XRAY)
      .label("X-Ray").description("Toggle X-Ray option (see through objects that don't have the property)")
      .update(NC_LOGIC);

  srna.add_bool_array("mask", OB_MAX_COL_MASKS, PROP_LAYER_MEMBER)
      .sdna_bitset("mask", 1 << 0)
      .label("Mask").description("Mask filter compared with object's collision group")
      .update(NC_LOGIC);
}

static void rna_def_keyboard_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "KeyboardSensor", "Sensor")
      .label("Keyboard Sensor").description("Sensor to detect keyboard events")
      .sdna_from("bKeyboardSensor", "data");

  srna.add_enum("key")
      .sdna("key")
      .items(rna_enum_event_type_items)
      .translation_context(BLT_I18NCONTEXT_UI_EVENTS)
      .funcs(nullptr, "rna_Sensor_keyboard_key_set", nullptr)
      .label("Key").description("")
      .translation_context(BLT_I18NCONTEXT_ID_WINDOWMANAGER)
      .update(NC_LOGIC);

  srna.add_enum("modifier_key_1")
      .sdna("qual")
      .items(rna_enum_event_type_items)
      .translation_context(BLT_I18NCONTEXT_UI_EVENTS)
      .funcs(nullptr, "rna_Sensor_keyboard_modifier_set", nullptr)
      .label("Modifier Key").description("Modifier key code")
      .update(NC_LOGIC);

  srna.add_enum("modifier_key_2")
      .sdna("qual2")
      .items(rna_enum_event_type_items)
      .translation_context(BLT_I18NCONTEXT_UI_EVENTS)
      .funcs(nullptr, "rna_Sensor_keyboard_modifier2_set", nullptr)
      .label("Second Modifier Key").description("Modifier key code")
      .update(NC_LOGIC);

  srna.add_string("target")
      .sdna("targetName")
      .label("Target").description("Property that receives the keystrokes in case a string is logged")
      .update(NC_LOGIC);

  srna.add_string("log")
      .sdna("toggleName")
      .label("Log Toggle").description("Property that indicates whether to log keystrokes as a string")
      .update(NC_LOGIC);

  srna.add_bool("use_all_keys")
      .sdna("type", 1)
      .label("All Keys").description("Trigger this sensor on any keystroke")
      .update(NC_LOGIC);
}

static void rna_def_property_sensor(BlenderRNA *brna)
{
  static const EnumPropertyItem prop_type_items[] = {
      {SENS_PROP_EQUAL, "PROPEQUAL", 0, "Equal", ""},
      {SENS_PROP_NEQUAL, "PROPNEQUAL", 0, "Not Equal", ""},
      {SENS_PROP_INTERVAL, "PROPINTERVAL", 0, "Interval", ""},
      {SENS_PROP_CHANGED, "PROPCHANGED", 0, "Changed", ""},
      /* {SENS_PROP_EXPRESSION, "PROPEXPRESSION", 0, "Expression", ""},  NOT_USED_IN_UI */
      {SENS_PROP_LESSTHAN, "PROPLESSTHAN", 0, "Less Than", ""},
      {SENS_PROP_GREATERTHAN, "PROPGREATERTHAN", 0, "Greater Than", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "PropertySensor", "Sensor")
      .label("Property Sensor").description("Sensor to detect values and changes in values of properties")
      .sdna_from("bPropertySensor", "data");

  srna.add_enum("evaluation_type")
      .sdna("type")
      .items(prop_type_items)
      .label("Evaluation Type").description("Type of property evaluation")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("")
      .update(NC_LOGIC);

  srna.add_string("value")
      .sdna("value")
      .label("Value").description("Check for this value in types in Equal, Not Equal, Less Than and Greater Than types")
      .update(NC_LOGIC);

  srna.add_string("value_min")
      .sdna("value")
      .label("Minimum Value").description("Minimum value in Interval type")
      .update(NC_LOGIC);

  srna.add_string("value_max")
      .sdna("maxvalue")
      .label("Maximum Value").description("Maximum value in Interval type")
      .update(NC_LOGIC);
}

static void rna_def_armature_sensor(BlenderRNA *brna)
{
  static const EnumPropertyItem prop_type_items[] = {
      {SENS_ARM_STATE_CHANGED, "STATECHG", 0, "State Changed", ""},
      {SENS_ARM_LIN_ERROR_BELOW, "LINERRORBELOW", 0, "Lin error below", ""},
      {SENS_ARM_LIN_ERROR_ABOVE, "LINERRORABOVE", 0, "Lin error above", ""},
      {SENS_ARM_ROT_ERROR_BELOW, "ROTERRORBELOW", 0, "Rot error below", ""},
      {SENS_ARM_ROT_ERROR_ABOVE, "ROTERRORABOVE", 0, "Rot error above", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ArmatureSensor", "Sensor")
      .label("Armature Sensor").description("Sensor to detect values and changes in values of IK solver")
      .sdna_from("bArmatureSensor", "data");

  srna.add_enum("test_type")
      .sdna("type")
      .items(prop_type_items)
      .label("Test").description("Type of value and test")
      .update(NC_LOGIC);

  srna.add_string("bone")
      .sdna("posechannel")
      .label("Bone Name").description("Identify the bone to check value from")
      .update(NC_LOGIC);

  srna.add_string("constraint")
      .sdna("constraint")
      .label("Constraint Name").description("Identify the bone constraint to check value from")
      .update(NC_LOGIC);

  srna.add_float("value")
      .sdna("value")
      .label("Compare Value").description("Value to be used in comparison")
      .update(NC_LOGIC);
}

static void rna_def_actuator_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "ActuatorSensor", "Sensor")
      .label("Actuator Sensor").description("Sensor to detect state modifications of actuators")
      .sdna_from("bActuatorSensor", "data");

  /* XXX if eventually have Logics using RNA 100%, we could use the actuator data-block isntead of
   * its name */
  srna.add_string("actuator")
      .sdna("name")
      .label("Actuator").description("Actuator name, actuator active state modifications will be detected")
      .update(NC_LOGIC);
}

static void rna_def_delay_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "DelaySensor", "Sensor")
      .label("Delay Sensor").description("Sensor to send delayed events")
      .sdna_from("bDelaySensor", "data");

  srna.add_int("delay")
      .label("Delay").description("Delay in number of logic tics before the positive trigger (default 60 per second)")
      .range(0, 5000)
      .update(NC_LOGIC);

  srna.add_int("duration")
      .label("Duration").description("If >0, delay in number of logic tics before the negative trigger following "
      "the positive trigger")
      .range(0, 5000)
      .update(NC_LOGIC);

  srna.add_bool("use_repeat")
      .sdna("flag", SENS_DELAY_REPEAT)
      .label("Repeat").description("Toggle repeat option (if selected, the sensor restarts after Delay+Duration "
      "logic tics)")
      .update(NC_LOGIC);
}

static void rna_def_collision_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "CollisionSensor", "Sensor")
      .label("Collision Sensor").description("Sensor to detect objects colliding with the current object, with more settings than " "the Touch sensor")
      .sdna_from("bCollisionSensor", "data");

  srna.add_bool("use_pulse")
      .sdna("mode", SENS_COLLISION_PULSE)
      .label("Pulse").description("Change to the set of colliding objects generates pulse")
      .update(NC_LOGIC);

  srna.add_bool("use_material")
      .sdna("mode", SENS_COLLISION_MATERIAL)
      .label("M/P").description("Toggle collision on material or property")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("Only look for objects with this property (blank = all objects)")
      .update(NC_LOGIC);

  /*XXX to make a setFunction to create a lookup with all materials in Blend File (not only this
   * object mat.) */
  srna.add_string("material")
      .sdna("materialName")
      .label("Material").description("Only look for objects with this material (blank = all objects)")
      .update(NC_LOGIC);

#  if 0
	/* XXX either use a data-block look up to store the string name (material)
	 * or to do a doversion and use a material pointer. */
  srna.add_pointer("material")
      .struct_type("Material")
      .editable()
      .sdna("ma")
      .label("Material").description("Only look for objects with this material (blank = all objects)");
#  endif
}

static void rna_def_radar_sensor(BlenderRNA *brna)
{
  static const EnumPropertyItem axis_items[] = {
      {SENS_RADAR_X_AXIS, "XAXIS", 0, "+X axis", ""},
      {SENS_RADAR_Y_AXIS, "YAXIS", 0, "+Y axis", ""},
      {SENS_RADAR_Z_AXIS, "ZAXIS", 0, "+Z axis", ""},
      {SENS_RADAR_NEG_X_AXIS, "NEGXAXIS", 0, "-X axis", ""},
      {SENS_RADAR_NEG_Y_AXIS, "NEGYAXIS", 0, "-Y axis", ""},
      {SENS_RADAR_NEG_Z_AXIS, "NEGZAXIS", 0, "-Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "RadarSensor", "Sensor")
      .label("Radar Sensor").description("Sensor to detect objects in a cone shaped radar emanating from the current object")
      .sdna_from("bRadarSensor", "data");

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("Only look for objects with this property (blank = all objects)")
      .update(NC_LOGIC);

  srna.add_enum("axis")
      .items(axis_items)
      .label("Axis").description("Along which axis the radar cone is cast")
      .update(NC_LOGIC);

  srna.add_float("angle", PROP_ANGLE)
      .range(0.0, DEG2RADF(179.9f))
      .label("Angle").description("Opening angle of the radar cone")
      .update(NC_LOGIC);

  srna.add_float("distance")
      .sdna("range")
      .range(0.0, 10000.0)
      .label("Distance").description("Depth of the radar cone")
      .update(NC_LOGIC);
}

static void rna_def_random_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "RandomSensor", "Sensor")
      .label("Random Sensor").description("Sensor to send random events")
      .sdna_from("bRandomSensor", "data");

  srna.add_int("seed")
      .range(0, 1000)
      .label("Seed").description("Initial seed of the generator (choose 0 for not random)")
      .update(NC_LOGIC);
}

static void rna_def_ray_sensor(BlenderRNA *brna)
{
  static const EnumPropertyItem axis_items[] = {
      {SENS_RAY_X_AXIS, "XAXIS", 0, "+X axis", ""},
      {SENS_RAY_Y_AXIS, "YAXIS", 0, "+Y axis", ""},
      {SENS_RAY_Z_AXIS, "ZAXIS", 0, "+Z axis", ""},
      {SENS_RAY_NEG_X_AXIS, "NEGXAXIS", 0, "-X axis", ""},
      {SENS_RAY_NEG_Y_AXIS, "NEGYAXIS", 0, "-Y axis", ""},
      {SENS_RAY_NEG_Z_AXIS, "NEGZAXIS", 0, "-Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_ray_type_items[] = {{SENS_COLLISION_PROPERTY,
                                                          "PROPERTY",
                                                          ICON_ACTION,
                                                          "Property",
                                                          "Use a property for ray intersections"},
                                                         {SENS_COLLISION_MATERIAL,
                                                          "MATERIAL",
                                                          ICON_MATERIAL_DATA,
                                                          "Material",
                                                          "Use a material for ray intersections"},
                                                         {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "RaySensor", "Sensor")
      .label("Ray Sensor").description("Sensor to detect intersections with a ray emanating from the current object")
      .sdna_from("bRaySensor", "data");

  srna.add_enum("ray_type")
      .sdna_bitflag("mode")
      .items(prop_ray_type_items)
      .label("Ray Type").description("Toggle collision on material or property")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("propname")
      .label("Property").description("Only look for objects with this property (blank = all objects)")
      .update(NC_LOGIC);

  srna.add_string("material")
      .sdna("matname")
      .label("Material").description("Only look for objects with this material (blank = all objects)")
      .update(NC_LOGIC);

#  if 0
	/* XXX either use a data-block look up to store the string name (material)
	 * or to do a doversion and use a material pointer. */
  srna.add_pointer("material")
      .struct_type("Material")
      .editable()
      .sdna("ma")
      .label("Material").description("Only look for objects with this material (blank = all objects)");
#  endif

  srna.add_bool("use_x_ray")
      .sdna("mode", SENS_RAY_XRAY)
      .label("X-Ray Mode").description("Toggle X-Ray option (see through objects that don't have the property)")
      .update(NC_LOGIC);

  srna.add_float("range")
      .range(0.01, 10000.0)
      .label("Range").description("Sense objects no farther than this distance")
      .update(NC_LOGIC);

  srna.add_enum("axis")
      .sdna("axisflag")
      .items(axis_items)
      .label("Axis").description("Along which axis the ray is cast")
      .update(NC_LOGIC);

  srna.add_bool_array("mask", OB_MAX_COL_MASKS, PROP_LAYER_MEMBER)
      .sdna_bitset("mask", 1 << 0)
      .label("Mask").description("Mask filter compared with object's collision group")
      .update(NC_LOGIC);
}

static void rna_def_movement_sensor(BlenderRNA *brna)
{
  static const EnumPropertyItem axis_items[] = {{SENS_MOVEMENT_X_AXIS, "XAXIS", 0, "+X axis", ""},
                                          {SENS_MOVEMENT_Y_AXIS, "YAXIS", 0, "+Y axis", ""},
                                          {SENS_MOVEMENT_Z_AXIS, "ZAXIS", 0, "+Z axis", ""},
                                          {SENS_MOVEMENT_NEG_X_AXIS, "NEGXAXIS", 0, "-X axis", ""},
                                          {SENS_MOVEMENT_NEG_Y_AXIS, "NEGYAXIS", 0, "-Y axis", ""},
                                          {SENS_MOVEMENT_NEG_Z_AXIS, "NEGZAXIS", 0, "-Z axis", ""},
                                          {SENS_MOVEMENT_ALL_AXIS, "ALLAXIS", 0, "All axis", ""},
                                          {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "MovementSensor", "Sensor")
      .label("Movement Sensor").description("Sensor to detect if the owner has moved")
      .sdna_from("bMovementSensor", "data");

  srna.add_enum("axis")
      .sdna("axisflag")
      .items(axis_items)
      .label("Axis").description("Along which axis movement has to be detected")
      .update(NC_LOGIC);

  srna.add_bool("use_local")
      .sdna("localflag", SENS_MOVEMENT_LOCAL)
      .label("Local").description("Toggle beetween local/global coordinates")
      .update(NC_LOGIC);

  srna.add_float("threshold")
      .sdna("threshold")
      .default_value(0.01f)
      .label("Threshold").description("Set Threshold")
      .range(0.001f, 10000.0f)
      .soft_range(0.001, 10000.0).step(0.1).precision(3)
      .update(NC_LOGIC);
}

static void rna_def_message_sensor(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "MessageSensor", "Sensor")
      .label("Message Sensor").description("Sensor to detect incoming messages")
      .sdna_from("bMessageSensor", "data");

  srna.add_string("subject")
      .label("Subject").description("Optional subject filter: only accept messages with this subject, "
                           "or empty to accept all")
      .update(NC_LOGIC);
}

static void rna_def_joystick_sensor(BlenderRNA *brna)
{

  static const EnumPropertyItem event_type_joystick_items[] = {
      {SENS_JOY_AXIS, "STICK_DIRECTIONS", 0, "Stick Directions", ""},
      {SENS_JOY_AXIS_SINGLE, "STICK_AXIS", 0, "Stick Axis", ""},
      {SENS_JOY_SHOULDER_TRIGGER, "SHOULDER_TRIGGERS", 0, "Shoulder Triggers", ""},
      {SENS_JOY_BUTTON, "BUTTONS", 0, "Buttons", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem axis_items[] = {
      {SENS_JOY_LEFT_STICK, "LEFT_STICK", 0, "Left Stick", ""},
      {SENS_JOY_RIGHT_STICK, "RIGHT_STICK", 0, "Right Stick", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem axis_direction_items[] = {
      {SENS_JOY_X_AXIS, "RIGHTAXIS", 0, "Right", ""},
      {SENS_JOY_Y_AXIS, "UPAXIS", 0, "Up", ""},
      {SENS_JOY_NEG_X_AXIS, "LEFTAXIS", 0, "Left", ""},
      {SENS_JOY_NEG_Y_AXIS, "DOWNAXIS", 0, "Down", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem axis_trigger_items[] = {
      {SENS_JOY_LEFT_SHOULDER_TRIGGER, "LEFT_SHOULDER_TRIGGER", 0, "Left Shoulder Trigger", ""},
      {SENS_JOY_RIGHT_SHOULDER_TRIGGER, "RIGHT_SHOULDER_TRIGGER", 0, "Right Shoulder Trigger", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem axis_single_items[] = {
      {SENS_JOY_LEFT_STICK_HORIZONTAL, "LEFT_STICK_HORIZONTAL", 0, "Left Stick Horizontal", ""},
      {SENS_JOY_LEFT_STICK_VERTICAL, "LEFT_STICK_VERTICAL", 0, "Left Stick Vertical", ""},
      {SENS_JOY_RIGHT_STICK_HORIZONTAL, "RIGHT_STICK_HORIZONTAL", 0, "Right Stick Horizontal", ""},
      {SENS_JOY_RIGHT_STICK_VERTICAL, "RIGHT_STICK_VERTICAL", 0, "Right Stick Vertical", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem button_items[] = {
      {SENS_JOY_BUTTON_A, "BUTTON_A", 0, "A", ""},
      {SENS_JOY_BUTTON_B, "BUTTON_B", 0, "B", ""},
      {SENS_JOY_BUTTON_X, "BUTTON_X", 0, "X", ""},
      {SENS_JOY_BUTTON_Y, "BUTTON_Y", 0, "Y", ""},
      {SENS_JOY_BUTTON_BACK, "BUTTON_BACK", 0, "Back", ""},
      {SENS_JOY_BUTTON_GUIDE, "BUTTON_GUIDE", 0, "Guide", ""},
      {SENS_JOY_BUTTON_START, "BUTTON_START", 0, "Start", ""},
      {SENS_JOY_BUTTON_STICK_LEFT, "BUTTON_STICK_LEFT", 0, "Left Stick", ""},
      {SENS_JOY_BUTTON_STICK_RIGHT, "BUTTON_STICK_RIGHT", 0, "Right Stick", ""},
      {SENS_JOY_BUTTON_SHOULDER_LEFT, "BUTTON_SHOULDER_LEFT", 0, "Left Shoulder", ""},
      {SENS_JOY_BUTTON_SHOULDER_RIGHT, "BUTTON_SHOULDER_RIGHT", 0, "Right Shoulder", ""},
      {SENS_JOY_BUTTON_DPAD_UP, "BUTTON_DPAD_UP", 0, "Dpad Up", ""},
      {SENS_JOY_BUTTON_DPAD_DOWN, "BUTTON_DPAD_DOWN", 0, "Dpad Down", ""},
      {SENS_JOY_BUTTON_DPAD_LEFT, "BUTTON_DPAD_LEFT", 0, "Dpad Left", ""},
      {SENS_JOY_BUTTON_DPAD_RIGHT, "BUTTON_DPAD_RIGHT", 0, "Dpad Right", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "JoystickSensor", "Sensor")
      .label("Joystick Sensor").description("Sensor to detect joystick events")
      .sdna_from("bJoystickSensor", "data");

  srna.add_int("joystick_index")
      .sdna("joyindex")
      .label("Joystick Index").description("Which joystick to use")
      .range(0, SENS_JOY_MAXINDEX - 1)
      .update(NC_LOGIC);

  srna.add_enum("event_type")
      .sdna("type")
      .items(event_type_joystick_items)
      .translation_context(BLT_I18NCONTEXT_UI_EVENTS)
      .label("Event Type").description("The type of event this joystick sensor is triggered on")
      .update(NC_LOGIC);

  srna.add_bool("use_all_events")
      .sdna("flag", SENS_JOY_ANY_EVENT)
      .label("All Events").description("Triggered by all events on this joystick's current type (axis/button)")
      .update(NC_LOGIC);

  /* Button */
  srna.add_enum("button_number")
      .sdna("button")
      .items(button_items)
      .label("Button").description("Which button to use")
      .update(NC_LOGIC);

  /* Axis */
  srna.add_enum("axis_number")
      .sdna("axis")
      .items(axis_items)
      .label("Stick").description("Which Stick to use")
      .update(NC_LOGIC);

  srna.add_enum("axis_direction")
      .sdna("axisf")
      .items(axis_direction_items)
      .label("Stick Direction").description("The direction of the stick")
      .update(NC_LOGIC);

  /* Triggers */
  srna.add_enum("axis_trigger_number")
      .sdna("axis_single")
      .items(axis_trigger_items)
      .label("Triggers").description("Which trigger to detect")
      .update(NC_LOGIC);

  /* Single Axis */
  srna.add_enum("single_axis_number")
      .sdna("axis_single")
      .items(axis_single_items)
      .label("Stick Axis").description("Which stick single axis (vertical/horizontal/other) to detect")
      .update(NC_LOGIC);

  /* Common */
  srna.add_int("axis_threshold")
      .sdna("precision")
      .label("Threshold").description("Threshold minimum to detect the stick/trigger")
      .range(0, 32768)
      .update(NC_LOGIC);
}

void RNA_def_sensor(BlenderRNA *brna)
{
  rna_def_sensor(brna);

  rna_def_always_sensor(brna);
  rna_def_near_sensor(brna);
  rna_def_mouse_sensor(brna);
  rna_def_keyboard_sensor(brna);
  rna_def_property_sensor(brna);
  rna_def_armature_sensor(brna);
  rna_def_actuator_sensor(brna);
  rna_def_delay_sensor(brna);
  rna_def_collision_sensor(brna);
  rna_def_radar_sensor(brna);
  rna_def_random_sensor(brna);
  rna_def_ray_sensor(brna);
  rna_def_movement_sensor(brna);
  rna_def_message_sensor(brna);
  rna_def_joystick_sensor(brna);
}

}  // namespace blender

#endif
