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

/** \file blender/makesrna/intern/rna_actuator.c
 *  \ingroup RNA
 */

#include <stdlib.h>

#include "DNA_actuator_types.h"
#include "DNA_constraint_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h" /* for MAXFRAME */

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
static const EnumPropertyItem actuator_type_items[] = {
    {ACT_ACTION, "ACTION", 0, "Action", ""},
    {ACT_ARMATURE, "ARMATURE", 0, "Armature", ""},
    {ACT_CAMERA, "CAMERA", 0, "Camera", ""},
    {ACT_COLLECTION, "COLLECTION", 0, "Collection", ""},
    {ACT_CONSTRAINT, "CONSTRAINT", 0, "Constraint", ""},
    {ACT_EDIT_OBJECT, "EDIT_OBJECT", 0, "Edit Object", ""},
    {ACT_2DFILTER, "FILTER_2D", 0, "Filter 2D", ""},
    {ACT_GAME, "GAME", 0, "Game", ""},
    {ACT_MESSAGE, "MESSAGE", 0, "Message", ""},
    {ACT_OBJECT, "MOTION", 0, "Motion", ""},
    {ACT_MOUSE, "MOUSE", 0, "Mouse", ""},
    {ACT_PARENT, "PARENT", 0, "Parent", ""},
    {ACT_PROPERTY, "PROPERTY", 0, "Property", ""},
    {ACT_RANDOM, "RANDOM", 0, "Random", ""},
    {ACT_SCENE, "SCENE", 0, "Scene", ""},
    {ACT_SOUND, "SOUND", 0, "Sound", ""},
    {ACT_STATE, "STATE", 0, "State", ""},
    {ACT_STEERING, "STEERING", 0, "Steering", ""},
    {ACT_VIBRATION, "VIBRATION", 0, "Vibration", ""},
    {ACT_VISIBILITY, "VISIBILITY", 0, "Visibility", ""},
    {0, nullptr, 0, nullptr, nullptr}};

}  // namespace blender

#ifdef RNA_RUNTIME

#  include "BKE_sca.hh"

namespace blender {

static StructRNA *rna_Actuator_refine(struct PointerRNA *ptr)
{
  bActuator *actuator = (bActuator *)ptr->data;

  switch (actuator->type) {
    case ACT_ACTION:
      return RNA_ActionActuator;
    case ACT_OBJECT:
      return RNA_ObjectActuator;
    case ACT_CAMERA:
      return RNA_CameraActuator;
    case ACT_SOUND:
      return RNA_SoundActuator;
    case ACT_PROPERTY:
      return RNA_PropertyActuator;
    case ACT_CONSTRAINT:
      return RNA_ConstraintActuator;
    case ACT_EDIT_OBJECT:
      return RNA_EditObjectActuator;
    case ACT_SCENE:
      return RNA_SceneActuator;
    case ACT_COLLECTION:
      return RNA_CollectionActuator;
    case ACT_RANDOM:
      return RNA_RandomActuator;
    case ACT_MESSAGE:
      return RNA_MessageActuator;
    case ACT_GAME:
      return RNA_GameActuator;
    case ACT_VIBRATION:
      return RNA_VibrationActuator;
    case ACT_VISIBILITY:
      return RNA_VisibilityActuator;
    case ACT_2DFILTER:
      return RNA_Filter2DActuator;
    case ACT_PARENT:
      return RNA_ParentActuator;
    case ACT_STATE:
      return RNA_StateActuator;
    case ACT_ARMATURE:
      return RNA_ArmatureActuator;
    case ACT_STEERING:
      return RNA_SteeringActuator;
    case ACT_MOUSE:
      return RNA_MouseActuator;
    default:
      return RNA_Actuator;
  }
}

static void rna_Actuator_name_set(PointerRNA *ptr, const char *value)
{
  Object *ob = (Object *)ptr->owner_id;
  bActuator *act = (bActuator *)ptr->data;
  BLI_strncpy_utf8(act->name, value, sizeof(act->name));
  BLI_uniquename(
      &ob->actuators, act, DATA_("Actuator"), '.', offsetof(bActuator, name), sizeof(act->name));
}

static void rna_Actuator_type_set(struct PointerRNA *ptr, int value)
{
  bActuator *act = (bActuator *)ptr->data;

  if (value != act->type) {
    act->type = value;
    BKE_sca_init_actuator(act);
  }
}

static void rna_ConstraintActuator_type_set(struct PointerRNA *ptr, int value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;

  if (value != ca->type) {
    ca->type = value;
    switch (ca->type) {
      case ACT_CONST_TYPE_ORI:
        /* negative axis not supported in the orientation mode */
        if (ELEM(ca->mode, ACT_CONST_DIRNX, ACT_CONST_DIRNY, ACT_CONST_DIRNZ))
          ca->mode = ACT_CONST_NONE;
        break;

      case ACT_CONST_TYPE_LOC:
      case ACT_CONST_TYPE_DIST:
      case ACT_CONST_TYPE_FH:
      default:
        break;
    }
  }
}

static float rna_ConstraintActuator_limitmin_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->flag & ACT_CONST_LOCX)
    fp = ca->minloc;
  else if (ca->flag & ACT_CONST_LOCY)
    fp = ca->minloc + 1;
  else if (ca->flag & ACT_CONST_LOCZ)
    fp = ca->minloc + 2;
  else if (ca->flag & ACT_CONST_ROTX)
    fp = ca->minrot;
  else if (ca->flag & ACT_CONST_ROTY)
    fp = ca->minrot + 1;
  else
    fp = ca->minrot + 2;

  return *fp;
}

static void rna_ConstraintActuator_limitmin_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->flag & ACT_CONST_LOCX)
    fp = ca->minloc;
  else if (ca->flag & ACT_CONST_LOCY)
    fp = ca->minloc + 1;
  else if (ca->flag & ACT_CONST_LOCZ)
    fp = ca->minloc + 2;
  else if (ca->flag & ACT_CONST_ROTX)
    fp = ca->minrot;
  else if (ca->flag & ACT_CONST_ROTY)
    fp = ca->minrot + 1;
  else
    fp = ca->minrot + 2;

  *fp = value;
}

static float rna_ConstraintActuator_limitmax_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->flag & ACT_CONST_LOCX)
    fp = ca->maxloc;
  else if (ca->flag & ACT_CONST_LOCY)
    fp = ca->maxloc + 1;
  else if (ca->flag & ACT_CONST_LOCZ)
    fp = ca->maxloc + 2;
  else if (ca->flag & ACT_CONST_ROTX)
    fp = ca->maxrot;
  else if (ca->flag & ACT_CONST_ROTY)
    fp = ca->maxrot + 1;
  else
    fp = ca->maxrot + 2;

  return *fp;
}

static void rna_ConstraintActuator_limitmax_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->flag & ACT_CONST_LOCX)
    fp = ca->maxloc;
  else if (ca->flag & ACT_CONST_LOCY)
    fp = ca->maxloc + 1;
  else if (ca->flag & ACT_CONST_LOCZ)
    fp = ca->maxloc + 2;
  else if (ca->flag & ACT_CONST_ROTX)
    fp = ca->maxrot;
  else if (ca->flag & ACT_CONST_ROTY)
    fp = ca->maxrot + 1;
  else
    fp = ca->maxrot + 2;

  *fp = value;
}

static float rna_ConstraintActuator_distance_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->minloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->minloc + 1;
  else
    fp = ca->minloc + 2;

  return *fp;
}

static void rna_ConstraintActuator_distance_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->minloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->minloc + 1;
  else
    fp = ca->minloc + 2;

  *fp = value;
}

static float rna_ConstraintActuator_range_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->maxloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->maxloc + 1;
  else
    fp = ca->maxloc + 2;

  return *fp;
}

static void rna_ConstraintActuator_range_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->maxloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->maxloc + 1;
  else
    fp = ca->maxloc + 2;

  *fp = value;
}

static float rna_ConstraintActuator_fhheight_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->minloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->minloc + 1;
  else
    fp = ca->minloc + 2;

  return *fp;
}

static void rna_ConstraintActuator_fhheight_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->minloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->minloc + 1;
  else
    fp = ca->minloc + 2;

  *fp = value;
}

static float rna_ConstraintActuator_spring_get(struct PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->maxloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->maxloc + 1;
  else
    fp = ca->maxloc + 2;

  return *fp;
}

static void rna_ConstraintActuator_spring_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;
  float *fp;

  if (ca->mode & (ACT_CONST_DIRPX | ACT_CONST_DIRNX))
    fp = ca->maxloc;
  else if (ca->mode & (ACT_CONST_DIRPY | ACT_CONST_DIRNY))
    fp = ca->maxloc + 1;
  else
    fp = ca->maxloc + 2;

  *fp = value;
}
/* ConstraintActuator uses the same property for Material and Property.
 * Therefore we need to clear the property when "use_material_detect" mode changes */
static void rna_Actuator_constraint_detect_material_set(struct PointerRNA *ptr, bool value)
{
  bActuator *act = (bActuator *)ptr->data;
  bConstraintActuator *ca = (bConstraintActuator *)act->data;

  bool old_value = (ca->flag & ACT_CONST_MATERIAL) ? true : false;

  if (old_value != value) {
    ca->flag ^= ACT_CONST_MATERIAL;
    ca->matprop[0] = '\0';
  }
}

static void rna_ActionActuator_add_set(struct PointerRNA *ptr, bool value)
{
  bActuator *act = (bActuator *)ptr->data;
  bActionActuator *aa = (bActionActuator *)act->data;

  if (value == true) {
    aa->flag &= ~ACT_IPOFORCE;
    aa->flag |= ACT_IPOADD;
  }
  else {
    aa->flag &= ~ACT_IPOADD;
  }
}

static void rna_ActionActuator_force_set(struct PointerRNA *ptr, bool value)
{
  bActuator *act = (bActuator *)ptr->data;
  bActionActuator *aa = (bActionActuator *)act->data;

  if (value == true) {
    aa->flag &= ~ACT_IPOADD;
    aa->flag |= ACT_IPOFORCE;
  }
  else {
    aa->flag &= ~ACT_IPOFORCE;
  }
}

static void rna_ObjectActuator_type_set(struct PointerRNA *ptr, int value)
{
  bActuator *act = (bActuator *)ptr->data;
  bObjectActuator *oa = (bObjectActuator *)act->data;
  if (value != oa->type) {
    oa->type = value;
    switch (oa->type) {
      case ACT_OBJECT_NORMAL:
        *oa = {};
        oa->flag = ACT_FORCE_LOCAL | ACT_TORQUE_LOCAL | ACT_DLOC_LOCAL | ACT_DROT_LOCAL;
        oa->type = ACT_OBJECT_NORMAL;
        break;

      case ACT_OBJECT_SERVO:
        *oa = {};
        oa->flag = ACT_LIN_VEL_LOCAL;
        oa->type = ACT_OBJECT_SERVO;
        oa->forcerot[0] = 30.0f;
        oa->forcerot[1] = 0.5f;
        oa->forcerot[2] = 0.0f;
        break;

      case ACT_OBJECT_CHARACTER:
        *oa = {};
        oa->flag = ACT_DLOC_LOCAL | ACT_DROT_LOCAL;
        oa->type = ACT_OBJECT_CHARACTER;
        break;
    }
  }
}

static void rna_ObjectActuator_integralcoefficient_set(struct PointerRNA *ptr, float value)
{
  bActuator *act = (bActuator *)ptr->data;
  bObjectActuator *oa = (bObjectActuator *)act->data;

  oa->forcerot[1] = value;
  oa->forcerot[0] = 60.0f * oa->forcerot[1];
}

static void rna_StateActuator_state_set(PointerRNA *ptr, const bool *values)
{
  bActuator *act = (bActuator *)ptr->data;
  bStateActuator *sa = (bStateActuator *)act->data;

  int i, tot = 0;

  /* ensure we always have some state selected */
  for (i = 0; i < OB_MAX_STATES; i++)
    if (values[i])
      tot++;

  if (tot == 0)
    return;

  for (i = 0; i < OB_MAX_STATES; i++) {
    if (values[i])
      sa->mask |= (1 << i);
    else
      sa->mask &= ~(1 << i);
  }
}

/* Always keep in alphabetical order */
Span<EnumPropertyItem> rna_Actuator_type_itemf(bContext *C,
                                               PointerRNA *ptr,
                                               PropertyRNA */*prop*/,
                                               Vector<EnumPropertyItem> &r_items)
{
  Object *ob = nullptr;

  if (ptr->type == RNA_Actuator || RNA_struct_is_a(ptr->type, RNA_Actuator)) {
    ob = (Object *)ptr->owner_id;
  }
  else {
    /* can't use ob from ptr->owner_id because that enum is also used by operators */
    ob = CTX_data_active_object(C);
  }

  /* Keep the RNA items in alphabetic order */
  if (ob != nullptr && ob->type == OB_ARMATURE) {
    RNA_enum_items_add_value(r_items, actuator_type_items, ACT_ARMATURE);
  }

  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_ACTION);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_CAMERA);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_COLLECTION);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_CONSTRAINT);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_EDIT_OBJECT);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_2DFILTER);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_GAME);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_MESSAGE);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_OBJECT);  // MOTION
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_MOUSE);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_PARENT);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_PROPERTY);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_RANDOM);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_SCENE);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_SOUND);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_STATE);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_STEERING);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_VIBRATION);
  RNA_enum_items_add_value(r_items, actuator_type_items, ACT_VISIBILITY);

  return r_items;
}

static void rna_Actuator_Armature_update(Main */*bmain*/,
                                         Scene */*scene*/,
                                         PointerRNA *ptr)
{
  bActuator *act = (bActuator *)ptr->data;
  bArmatureActuator *aa = (bArmatureActuator *)act->data;
  Object *ob = (Object *)ptr->owner_id;

  char *posechannel = aa->posechannel;
  char *constraint = aa->constraint;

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

/* The file property is shared by modes: only game loading wants the browser limited to
 * blend-files, the screenshot mode writes images. */
static std::optional<std::string> rna_GameActuator_filename_filter(const bContext * /*C*/,
                                                                   PointerRNA *ptr,
                                                                   PropertyRNA * /*prop*/)
{
  const bActuator *act = (const bActuator *)ptr->data;
  const bGameActuator *ga = (const bGameActuator *)act->data;
  if (ELEM(ga->type, ACT_GAME_LOAD, ACT_GAME_START)) {
    return "*.blend";
  }
  return std::nullopt;
}

static void rna_SteeringActuator_navmesh_set(PointerRNA *ptr,
                                             PointerRNA value,
                                             struct ReportList */*reports*/)
{
  bActuator *act = (bActuator *)ptr->data;
  bSteeringActuator *sa = (bSteeringActuator *)act->data;

  Object *obj = (Object *)value.data;
  if (obj && obj->body_type == OB_BODY_TYPE_NAVMESH)
    sa->navmesh = obj;
  else
    sa->navmesh = nullptr;
}

/* note: the following set functions exists only to avoid id refcounting */
static void rna_Actuator_editobject_mesh_set(PointerRNA *ptr,
                                             PointerRNA value,
                                             struct ReportList */*reports*/)
{
  bActuator *act = (bActuator *)ptr->data;
  bEditObjectActuator *eoa = (bEditObjectActuator *)act->data;

    eoa->me = (Mesh *)value.data;
  }

}  // namespace blender

#else
  
namespace blender {

static void rna_def_actuator(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "Actuator", static_cast<const char *>(nullptr))
      .label("Actuator").description("Actuator to apply actions in the game engine")
      .sdna("bActuator")
      .refine_func("rna_Actuator_refine");

  srna.add_string("name")
      .label("Name").description("")
      .funcs(nullptr, nullptr, "rna_Actuator_name_set")
      .name_property();

  srna.add_enum("type")
      .animatable(false)
      .items(actuator_type_items)
      .funcs(nullptr, "rna_Actuator_type_set", "rna_Actuator_type_itemf")
      .label("Type").description("");

  srna.add_bool("pin")
      .sdna("flag", ACT_PIN)
      .label("Pinned").description("Display when not linked to a visible states controller")
      .icon(ICON_UNPINNED, 1)
      .update(NC_LOGIC);

  srna.add_bool("show_expanded")
      .sdna("flag", ACT_SHOW)
      .label("Expanded").description("Set actuator expanded in the user interface")
      .icon(ICON_TRIA_RIGHT, 1);

  srna.add_bool("active")
      .sdna_negative("flag", ACT_DEACTIVATE)
      .label("Active").description("Set the active state of the actuator")
      .update(NC_LOGIC);

  RNA_api_actuator(srna);
}

static void rna_def_action_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_ACTION_PLAY, "PLAY", 0, "Play", ""},
      {ACT_ACTION_PINGPONG, "PINGPONG", 0, "Ping Pong", ""},
      {ACT_ACTION_FLIPPER, "FLIPPER", 0, "Flipper", ""},
      {ACT_ACTION_LOOP_STOP, "LOOPSTOP", 0, "Loop Stop", ""},
      {ACT_ACTION_LOOP_END, "LOOPEND", 0, "Loop End", ""},
      {ACT_ACTION_FROM_PROP, "PROPERTY", 0, "Property", ""},
#  ifdef __NLA_ACTION_BY_MOTION_ACTUATOR
      {ACT_ACTION_MOTION, "MOTION", 0, "Displacement", ""},
#  endif
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_blend_items[] = {{ACT_ACTION_BLEND, "BLEND", 0, "Blend", ""},
                                                      {ACT_ACTION_ADD, "ADD", 0, "Add", ""},
                                                      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ActionActuator", "Actuator")
      .label("Action Actuator").description("Actuator to control the object movement")
      .sdna_from("bActionActuator", "data");

  srna.add_enum("play_mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Action Type").description("Action playback type")
      .update(NC_LOGIC);

  srna.add_pointer("action")
      .sdna("act")
      .struct_type("Action")
      .editable()
      .id_refcount()
      .label("Action").description("")
      .update(NC_LOGIC);

  srna.add_bool("use_continue_last_frame")
      .sdna_negative("end_reset", 1)
      .label("Continue").description("Restore last frame when switching on/off, otherwise play from the start each time")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("Use this property to define the Action position")
      .update(NC_LOGIC);

  srna.add_float("frame_start")
      .sdna("sta")
      .soft_range(0.0, MAXFRAME).step(100).precision(2)
      .label("Start Frame").description("")
      .update(NC_LOGIC);

  srna.add_float("frame_end")
      .sdna("end")
      .soft_range(0.0, MAXFRAME).step(100).precision(2)
      .label("End Frame").description("")
      .update(NC_LOGIC);

  srna.add_int("frame_blend_in")
      .sdna("blendin")
      .range(0, 32767)
      .label("Blendin").description("Number of frames of motion blending")
      .update(NC_LOGIC);

  srna.add_int("priority")
      .range(0, 100)
      .label("Priority").description("Execution priority - lower numbers will override actions with higher numbers " "(with 2 or more actions at once, the overriding channels must be lower in the stack)")
      .update(NC_LOGIC);

  srna.add_int("layer")
      .range(0, 32766) /* This should match BL_ActionManager::MAX_ACTION_LAYERS - 1 */
      .label("Layer").description("The animation layer to play the action on")
      .update(NC_LOGIC);

  srna.add_float("layer_weight")
      .range(0.0, 1.0)
      .label("Layer Weight").description("How much of the previous layer to blend into this one")
      .update(NC_LOGIC);

  srna.add_string("frame_property")
      .sdna("frameProp")
      .label("Frame Property").description("Assign the action's current frame number to this property")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_additive")
      .sdna("flag", ACT_IPOADD)
      .funcs(nullptr, "rna_ActionActuator_add_set")
      .label("Add").description("Action is added to the current loc/rot/scale in global or local coordinate according to " "Local flag")
      .update(NC_LOGIC);

  srna.add_bool("use_force")
      .sdna("flag", ACT_IPOFORCE)
      .funcs(nullptr, "rna_ActionActuator_force_set")
      .label("Force").description("Apply Action as a global or local force depending on the local option " "(dynamic objects only)")
      .update(NC_LOGIC);

  srna.add_bool("use_local")
      .sdna("flag", ACT_IPOLOCAL)
      .label("L").description("Let the Action act in local coordinates, used in Force and Add mode")
      .update(NC_LOGIC);

  srna.add_bool("apply_to_children")
      .sdna("flag", ACT_IPOCHILD)
      .label("Child").description("Update Action on all children Objects as well")
      .update(NC_LOGIC);

  srna.add_enum("blend_mode")
      .sdna("blend_mode")
      .items(prop_blend_items)
      .label("Blend Mode").description("How this layer is blended with previous layers")
      .update(NC_LOGIC);

#  ifdef __NLA_ACTION_BY_MOTION_ACTUATOR
  srna.add_float("stride_length")
      .sdna("stridelength")
      .range(0.0, 2500.0)
      .label("Cycle").description("Distance covered by a single cycle of the action")
      .update(NC_LOGIC);
#  endif
}

static void rna_def_object_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_OBJECT_NORMAL, "OBJECT_NORMAL", 0, "Simple Motion", ""},
      {ACT_OBJECT_SERVO, "OBJECT_SERVO", 0, "Servo Control", ""},
      {ACT_OBJECT_CHARACTER, "OBJECT_CHARACTER", 0, "Character Motion", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_servo_type_items[] = {
      {ACT_SERVO_LINEAR, "SERVO_LINEAR", 0, "Linear", ""},
      {ACT_SERVO_ANGULAR, "SERVO_ANGULAR", 0, "Angular", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ObjectActuator", "Actuator")
      .label("Motion Actuator").description("Actuator to control the object movement")
      .sdna_from("bObjectActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .funcs(nullptr, "rna_ObjectActuator_type_set", nullptr)
      .label("Motion Type").description("Specify the motion system")
      .update(NC_LOGIC);

  srna.add_enum("servo_mode")
      .sdna("servotype")
      .items(prop_servo_type_items)
      .label("Servo Type").description("Specify the servo control system");

  srna.add_pointer("reference_object")
      .struct_type("Object")
      .sdna("reference")
      .editable()
      .label("Reference Object").description("Reference object for velocity calculation, leave empty for world reference")
      .update(NC_LOGIC);

  srna.add_int("damping")
      .soft_range(0, 1000).step(1)
      .label("Damping Frames").description("Number of frames to reach the target velocity")
      .update(NC_LOGIC);

  srna.add_float("proportional_coefficient")
      .sdna("forcerot[0]")
      .soft_range(0.0, 200.0).step(10).precision(2)
      .label("Proportional Coefficient").description("Typical value is 60x integral coefficient")
      .update(NC_LOGIC);

  srna.add_float("integral_coefficient")
      .sdna("forcerot[1]")
      .soft_range(0.0, 3.0).step(10).precision(2)
      .funcs(nullptr, "rna_ObjectActuator_integralcoefficient_set", nullptr)
      .label("Integral Coefficient").description("Low value (0.01) for slow response, high value (0.5) for fast response")
      .update(NC_LOGIC);

  srna.add_float("derivate_coefficient")
      .sdna("forcerot[2]")
      .soft_range(-100.0, 100.0).step(10).precision(2)
      .label("Derivate Coefficient").description("Not required, high values can cause instability")
      .update(NC_LOGIC);

  /* Servo Limit */
  srna.add_float("force_max_x")
      .sdna("dloc[0]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Max").description("Upper limit for X force")
      .update(NC_LOGIC);

  srna.add_float("force_min_x")
      .sdna("drot[0]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Min").description("Lower limit for X force")
      .update(NC_LOGIC);

  srna.add_float("force_max_y")
      .sdna("dloc[1]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Max").description("Upper limit for Y force")
      .update(NC_LOGIC);

  srna.add_float("force_min_y")
      .sdna("drot[1]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Min").description("Lower limit for Y force")
      .update(NC_LOGIC);

  srna.add_float("force_max_z")
      .sdna("dloc[2]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Max").description("Upper limit for Z force")
      .update(NC_LOGIC);

  srna.add_float("force_min_z")
      .sdna("drot[2]")
      .soft_range(-100.0, 100.0).step(1).precision(2)
      .label("Min").description("Lower limit for Z force")
      .update(NC_LOGIC);

  /* floats 3 Arrays*/
  srna.add_float_array("offset_location", 3, PROP_XYZ)
      .sdna("dloc")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Loc").description("Location")
      .update(NC_LOGIC);

  srna.add_float_array("offset_rotation", 3, PROP_EULER)
      .sdna("drot")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Rot").description("Rotation")
      .update(NC_LOGIC);

  srna.add_float_array("force", 3, PROP_XYZ)
      .sdna("forceloc")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Force").description("Force")
      .update(NC_LOGIC);

  srna.add_float_array("torque", 3, PROP_XYZ)
      .sdna("forcerot")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Torque").description("Torque")
      .update(NC_LOGIC);

  srna.add_float_array("linear_velocity", 3, PROP_XYZ)
      .sdna("linearvelocity")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Linear Velocity").description("Linear velocity (in Servo mode it sets the target relative linear velocity, it will be " "achieved by automatic application of force - Null velocity is a valid target)")
      .update(NC_LOGIC);

  srna.add_float_array("angular_velocity", 3, PROP_XYZ)
      .sdna("angularvelocity")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Angular Velocity").description("Angular velocity")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_local_location")
      .sdna("flag", ACT_DLOC_LOCAL)
      .label("L").description("Location is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_local_rotation")
      .sdna("flag", ACT_DROT_LOCAL)
      .label("L").description("Rotation is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_local_force")
      .sdna("flag", ACT_FORCE_LOCAL)
      .label("L").description("Force is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_local_torque")
      .sdna("flag", ACT_TORQUE_LOCAL)
      .label("L").description("Torque is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_local_linear_velocity")
      .sdna("flag", ACT_LIN_VEL_LOCAL)
      .label("L").description("Velocity is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_local_angular_velocity")
      .sdna("flag", ACT_ANG_VEL_LOCAL)
      .label("L").description("Angular velocity is defined in local coordinates")
      .update(NC_LOGIC);

  srna.add_bool("use_add_linear_velocity")
      .sdna("flag", ACT_ADD_LIN_VEL)
      .label("Add").description("Toggles between ADD and SET linV")
      .update(NC_LOGIC);

  srna.add_bool("use_add_character_location")
      .sdna("flag", ACT_ADD_CHAR_LOC)
      .label("Add").description("Toggle between ADD and SET character location")
      .update(NC_LOGIC);

  srna.add_bool("use_servo_limit_x")
      .sdna("flag", ACT_SERVO_LIMIT_X)
      .label("X").description("Set limit to force/torque along the X axis")
      .update(NC_LOGIC);

  srna.add_bool("use_servo_limit_y")
      .sdna("flag", ACT_SERVO_LIMIT_Y)
      .label("Y").description("Set limit to force/torque along the Y axis")
      .update(NC_LOGIC);

  srna.add_bool("use_servo_limit_z")
      .sdna("flag", ACT_SERVO_LIMIT_Z)
      .label("Z").description("Set limit to force/torque along the Z axis")
      .update(NC_LOGIC);

  srna.add_bool("use_character_jump")
      .sdna("flag", ACT_CHAR_JUMP)
      .label("Jump").description("Make the character jump using the settings in the physics properties")
      .update(NC_LOGIC);
}

static void rna_def_camera_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_axis_items[] = {
      {OB_POSX, "POS_X", 0, "+X", "Camera tries to get behind the X axis"},
      {OB_POSY, "POS_Y", 0, "+Y", "Camera tries to get behind the Y axis"},
      {OB_NEGX, "NEG_X", 0, "-X", "Camera tries to get behind the -X axis"},
      {OB_NEGY, "NEG_Y", 0, "-Y", "Camera tries to get behind the -Y axis"},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "CameraActuator", "Actuator")
      .label("Camera Actuator").description("")
      .sdna_from("bCameraActuator", "data");

  srna.add_pointer("object")
      .struct_type("Object")
      .sdna("ob")
      .editable()
      .label("Camera Object").description("Look at this Object")
      .update(NC_LOGIC);

  /* floats */
  srna.add_float("height")
      .soft_range(0.0, 20.0).step(1).precision(2)
      .label("Height").description("")
      .update(NC_LOGIC);

  srna.add_float("min")
      .soft_range(0.0, 20.0).step(1).precision(2)
      .label("Min").description("")
      .update(NC_LOGIC);

  srna.add_float("max")
      .soft_range(0.0, 20.0).step(1).precision(2)
      .label("Max").description("")
      .update(NC_LOGIC);

  srna.add_float("damping")
      .sdna("damping")
      .range(0, 10.0)
      .soft_range(0, 5.0).step(1).precision(2)
      .label("Damping").description("Strength of the constraint that drives the camera behind the target")
      .update(NC_LOGIC);

  /* +x/+y/-x/-y */
  srna.add_enum("axis")
      .sdna("axis")
      .items(prop_axis_items)
      .label("Axis").description("Axis the Camera will try to get behind")
      .update(NC_LOGIC);
}

static void rna_def_sound_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_SND_PLAY_STOP_SOUND, "PLAYSTOP", 0, "Play Stop", ""},
      {ACT_SND_PLAY_END_SOUND, "PLAYEND", 0, "Play End", ""},
      {ACT_SND_LOOP_STOP_SOUND, "LOOPSTOP", 0, "Loop Stop", ""},
      {ACT_SND_LOOP_END_SOUND, "LOOPEND", 0, "Loop End", ""},
      {ACT_SND_LOOP_BIDIRECTIONAL_SOUND, "LOOPBIDIRECTIONAL", 0, "Loop Bidirectional", ""},
      {ACT_SND_LOOP_BIDIRECTIONAL_STOP_SOUND,
       "LOOPBIDIRECTIONALSTOP",
       0,
       "Loop Bidirectional Stop",
       ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "SoundActuator", "Actuator")
      .label("Sound Actuator").description("Actuator to handle sound")
      .sdna_from("bSoundActuator", "data");

  srna.add_pointer("sound")
      .struct_type("Sound")
      .editable()
      .label("Sound").description("Sound file")
      .update(NC_LOGIC);

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Play Mode").description("")
      .update(NC_LOGIC);

  srna.add_float("volume")
      .soft_range(0.0, 1.0).step(1).precision(2)
      .range(0.0, 2.0)
      .label("Volume").description("Initial volume of the sound")
      .translation_context(BLT_I18NCONTEXT_ID_SOUND)
      .update(NC_LOGIC);

  srna.add_float("pitch")
      .soft_range(-12.0, 12.0).step(1).precision(2)
      .label("Pitch").description("Pitch of the sound")
      .translation_context(BLT_I18NCONTEXT_ID_SOUND)
      .update(NC_LOGIC);

  /* floats - 3D Parameters */
  srna.add_float("gain_3d_min")
      .sdna("sound3D.min_gain")
      .soft_range(0.0, 1.0).step(1).precision(2)
      .label("Minimum Gain").description("The minimum gain of the sound, no matter how far it is away")
      .update(NC_LOGIC);

  srna.add_float("gain_3d_max")
      .sdna("sound3D.max_gain")
      .soft_range(0.0, 1.0).step(1).precision(2)
      .label("Maximum Gain").description("The maximum gain of the sound, no matter how near it is")
      .update(NC_LOGIC);

  srna.add_float("distance_3d_reference")
      .sdna("sound3D.reference_distance")
      .soft_range(0.0, FLT_MAX).step(1).precision(2)
      .label("Reference Distance").description("The distance where the sound has a gain of 1.0")
      .update(NC_LOGIC);

  srna.add_float("distance_3d_max")
      .sdna("sound3D.max_distance")
      .soft_range(0.0, FLT_MAX).step(1).precision(2)
      .label("Maximum Distance").description("The maximum distance at which you can hear the sound")
      .update(NC_LOGIC);

  srna.add_float("rolloff_factor_3d")
      .sdna("sound3D.rolloff_factor")
      .soft_range(0.0, 5.0).step(1).precision(2)
      .label("Rolloff").description("The influence factor on volume depending on distance")
      .update(NC_LOGIC);

  srna.add_float("cone_outer_gain_3d")
      .sdna("sound3D.cone_outer_gain")
      .soft_range(0.0, 1.0).step(1).precision(2)
      .label("Cone Outer Gain").description("The gain outside the outer cone (the gain in the outer cone will be interpolated " "between this value and the normal gain in the inner cone)")
      .update(NC_LOGIC);

  srna.add_float("cone_outer_angle_3d", PROP_ANGLE)
      .sdna("sound3D.cone_outer_angle")
      .soft_range(0.0, DEG2RADF(360.0f)).step(1).precision(2)
      .label("Cone Outer Angle").description("The angle of the outer cone")
      .update(NC_LOGIC);

  srna.add_float("cone_inner_angle_3d", PROP_ANGLE)
      .sdna("sound3D.cone_inner_angle")
      .soft_range(0.0, DEG2RADF(360.0f)).step(1).precision(2)
      .label("Cone Inner Angle").description("The angle of the inner cone")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_sound_3d")
      .sdna("flag", ACT_SND_3D_SOUND)
      .label("3D Sound").description("Enable/Disable 3D Sound")
      .update(NC_LOGIC);

  srna.add_bool("use_preload")
      .sdna("flag", ACT_SND_PRELOAD)
      .label("Buffer Sound").description("Preload sound. Improves playing for small/medium repetitive sounds")
      .update(NC_LOGIC);
}

static void rna_def_property_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_PROP_ASSIGN, "ASSIGN", 0, "Assign", ""},
      {ACT_PROP_ADD, "ADD", 0, "Add", ""},
      {ACT_PROP_COPY, "COPY", 0, "Copy", ""},
      {ACT_PROP_TOGGLE, "TOGGLE", 0, "Toggle", "For bool/int/float/timer properties only"},
      {ACT_PROP_LEVEL, "LEVEL", 0, "Level", "For bool/int/float/timer properties only"},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "PropertyActuator", "Actuator")
      .label("Property Actuator").description("Actuator to handle properties")
      .sdna_from("bPropertyActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Mode").description("")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("name")
      .label("Property").description("The name of the property")
      .update(NC_LOGIC);

  srna.add_string("value")
      .label("Value").description("The name of the property or the value to use (use \"\" around strings)")
      .update(NC_LOGIC);

  /* Copy Mode */
  srna.add_pointer("object")
      .struct_type("Object")
      .sdna("ob")
      .editable()
      .label("Object").description("Copy from this Object")
      .update(NC_LOGIC);

  /*XXX add even magic'er property lookup (need to look for the property list of the target object)
   */
  srna.add_string("object_property")
      .sdna("value")
      .label("Property Name").description("Copy this property")
      .update(NC_LOGIC);
}

static void rna_def_constraint_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_CONST_TYPE_LOC, "LOC", 0, "Location Constraint", ""},
      {ACT_CONST_TYPE_DIST, "DIST", 0, "Distance Constraint", ""},
      {ACT_CONST_TYPE_ORI, "ORI", 0, "Orientation Constraint", ""},
      {ACT_CONST_TYPE_FH, "FH", 0, "Force Field Constraint", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_limit_items[] = {{ACT_CONST_NONE, "NONE", 0, "None", ""},
                                                      {ACT_CONST_LOCX, "LOCX", 0, "Loc X", ""},
                                                      {ACT_CONST_LOCY, "LOCY", 0, "Loc Y", ""},
                                                      {ACT_CONST_LOCZ, "LOCZ", 0, "Loc Z", ""},
                                                      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_direction_items[] = {
      {ACT_CONST_NONE, "NONE", 0, "None", ""},
      {ACT_CONST_DIRPX, "DIRPX", 0, "X axis", ""},
      {ACT_CONST_DIRPY, "DIRPY", 0, "Y axis", ""},
      {ACT_CONST_DIRPZ, "DIRPZ", 0, "Z axis", ""},
      {ACT_CONST_DIRNX, "DIRNX", 0, "-X axis", ""},
      {ACT_CONST_DIRNY, "DIRNY", 0, "-Y axis", ""},
      {ACT_CONST_DIRNZ, "DIRNZ", 0, "-Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_direction_pos_items[] = {
      {ACT_CONST_NONE, "NONE", 0, "None", ""},
      {ACT_CONST_DIRPX, "DIRPX", 0, "X axis", ""},
      {ACT_CONST_DIRPY, "DIRPY", 0, "Y axis", ""},
      {ACT_CONST_DIRPZ, "DIRPZ", 0, "Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ConstraintActuator", "Actuator")
      .label("Constraint Actuator").description("Actuator to handle Constraints")
      .sdna_from("bConstraintActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .funcs(nullptr, "rna_ConstraintActuator_type_set", nullptr)
      .label("Constraints Mode").description("The type of the constraint")
      .update(NC_LOGIC);

  srna.add_enum("limit")
      .sdna("flag")
      .items(prop_limit_items)
      .label("Limit").description("")
      .update(NC_LOGIC);

  srna.add_enum("direction")
      .sdna("mode")
      .items(prop_direction_items)
      .label("Direction").description("Direction of the ray")
      .update(NC_LOGIC);

  srna.add_enum("direction_axis")
      .sdna("mode")
      .items(prop_direction_items)
      .label("Direction").description("Select the axis to be aligned along the reference direction")
      .update(NC_LOGIC);

  /* ACT_CONST_TYPE_LOC */
  srna.add_float("limit_min")
      .funcs("rna_ConstraintActuator_limitmin_get", "rna_ConstraintActuator_limitmin_set", nullptr)
      .soft_range(-2000.f, 2000.f).step(1).precision(2)
      .label("Min").description("")
      .update(NC_LOGIC);

  srna.add_float("limit_max")
      .funcs("rna_ConstraintActuator_limitmax_get", "rna_ConstraintActuator_limitmax_set", nullptr)
      .soft_range(-2000.f, 2000.f).step(1).precision(2)
      .label("Max").description("")
      .update(NC_LOGIC);

  srna.add_int("damping")
      .sdna("damp")
      .soft_range(0, 100).step(1)
      .label("Damping").description("Damping factor: time constant (in frame) of low pass filter")
      .update(NC_LOGIC);

  /* ACT_CONST_TYPE_DIST */
  srna.add_float("range")
      .funcs("rna_ConstraintActuator_range_get", "rna_ConstraintActuator_range_set", nullptr)
      .soft_range(0.f, 2000.f).step(1).precision(2)
      .label("Range").description("Maximum length of ray")
      .update(NC_LOGIC);

  srna.add_float("distance")
      .funcs("rna_ConstraintActuator_distance_get", "rna_ConstraintActuator_distance_set", nullptr)
      .soft_range(-2000.f, 2000.f).step(1).precision(2)
      .label("Distance").description("Keep this distance to target")
      .update(NC_LOGIC);

  /*XXX to use a pointer or add a material lookup */
  srna.add_string("material")
      .sdna("matprop")
      .editable()
      .label("Material").description("Ray detects only Objects with this material")
      .update(NC_LOGIC);

  /*XXX add magic property lookup */
  srna.add_string("property")
      .sdna("matprop")
      .label("Property").description("Ray detects only Objects with this property")
      .update(NC_LOGIC);

  srna.add_int("time")
      .soft_range(0, 1000).step(1)
      .label("Time").description("Maximum activation time in frame, 0 for unlimited")
      .update(NC_LOGIC);

  srna.add_int("damping_rotation")
      .sdna("rotdamp")
      .soft_range(0, 100).step(1)
      .label("RotDamp").description("Use a different damping for orientation")
      .update(NC_LOGIC);

  /* ACT_CONST_TYPE_ORI */
  srna.add_enum("direction_axis_pos")
      .sdna("mode")
      .items(prop_direction_pos_items)
      .label("Direction").description("Select the axis to be aligned along the reference direction")
      .update(NC_LOGIC);

  srna.add_float_array("rotation_max", 3, PROP_XYZ)
      .sdna("maxrot")
      .soft_range(-2000.0, 2000.0).step(10).precision(2)
      .label("Reference Direction").description("Reference Direction")
      .update(NC_LOGIC);

  srna.add_float("angle_min", PROP_ANGLE)
      .sdna("minloc[0]")
      .range(0.0f, DEG2RADF(180.0f))
      .label("Min Angle").description("Minimum angle to maintain with target direction " "(no correction is done if angle with target direction is between min and max)")
      .update(NC_LOGIC);

  srna.add_float("angle_max", PROP_ANGLE)
      .sdna("maxloc[0]")
      .range(0.0f, DEG2RADF(180.0f))
      .label("Max Angle").description("Maximum angle allowed with target direction " "(no correction is done if angle with target direction is between min and max)")
      .update(NC_LOGIC);

  /* ACT_CONST_TYPE_FH */
  srna.add_float("fh_height")
      .funcs("rna_ConstraintActuator_fhheight_get", "rna_ConstraintActuator_fhheight_set", nullptr)
      .soft_range(0.01, 2000.0).step(10).precision(2)
      .label("Distance").description("Height of the force field area")
      .update(NC_LOGIC);

  srna.add_float("fh_force")
      .funcs("rna_ConstraintActuator_spring_get", "rna_ConstraintActuator_spring_set", nullptr)
      .soft_range(0.0, 1.0).step(10).precision(2)
      .label("Force").description("Spring force within the force field area")
      .update(NC_LOGIC);

  srna.add_float("fh_damping")
      .sdna("maxrot[0]")
      .soft_range(0.0, 1.0).step(10).precision(2)
      .label("Damping").description("Damping factor of the force field spring")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_force_distance")
      .sdna("flag", ACT_CONST_DISTANCE)
      .label("Force Distance").description("Force distance of object to point of impact of ray")
      .update(NC_LOGIC);

  srna.add_bool("use_local")
      .sdna("flag", ACT_CONST_LOCAL)
      .label("L").description("Set ray along object's axis or global axis")
      .update(NC_LOGIC);

  srna.add_bool("use_normal")
      .sdna("flag", ACT_CONST_NORMAL)
      .label("N").description("Set object axis along (local axis) or parallel (global axis) to the normal at " "hit position")
      .update(NC_LOGIC);

  srna.add_bool("use_persistent")
      .sdna("flag", ACT_CONST_PERMANENT)
      .label("PER").description("Persistent actuator: stays active even if ray does not reach target")
      .update(NC_LOGIC);

  /*XXX to use an enum instead of a flag if possible */
  srna.add_bool("use_material_detect")
      .sdna("flag", ACT_CONST_MATERIAL)
      .label("M/P").description("Detect material instead of property")
      .funcs(nullptr, "rna_Actuator_constraint_detect_material_set")
      .update(NC_LOGIC);

  srna.add_bool("use_fh_paralel_axis")
      .sdna("flag", ACT_CONST_DOROTFH)
      .label("Rot Fh").description("Keep object axis parallel to normal")
      .update(NC_LOGIC);

  srna.add_bool("use_fh_normal")
      .sdna("flag", ACT_CONST_NORMAL)
      .label("N").description("Add a horizontal spring force on slopes")
      .update(NC_LOGIC);
}

static void rna_def_edit_object_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_dyn_items[] = {
      {ACT_EDOB_RESTORE_DYN, "RESTOREDYN", 0, "Restore Dynamics", ""},
      {ACT_EDOB_SUSPEND_DYN, "SUSPENDDYN", 0, "Suspend Dynamics", ""},
      {ACT_EDOB_ENABLE_RB, "ENABLERIGIDBODY", 0, "Enable Rigid Body", ""},
      {ACT_EDOB_DISABLE_RB, "DISABLERIGIDBODY", 0, "Disable Rigid Body", ""},
      {ACT_EDOB_SET_MASS, "SETMASS", 0, "Set Mass", ""},
      {ACT_EDOB_RESTORE_PHY, "RESTOREPHY", 0, "Restore Physics", ""},
      {ACT_EDOB_SUSPEND_PHY, "SUSPENDPHY", 0, "Suspend Physics", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_EDOB_ADD_OBJECT, "ADDOBJECT", 0, "Add Object", ""},
      {ACT_EDOB_END_OBJECT, "ENDOBJECT", 0, "End Object", ""},
      {ACT_EDOB_REPLACE_MESH, "REPLACEMESH", 0, "Replace Mesh", ""},
      {ACT_EDOB_TRACK_TO, "TRACKTO", 0, "Track to", ""},
      {ACT_EDOB_DYNAMICS, "DYNAMICS", 0, "Dynamics", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_track_axis_items[] = {
      {ACT_TRACK_TRAXIS_X, "TRACKAXISX", 0, "X axis", ""},
      {ACT_TRACK_TRAXIS_Y, "TRACKAXISY", 0, "Y axis", ""},
      {ACT_TRACK_TRAXIS_Z, "TRACKAXISZ", 0, "Z axis", ""},
      {ACT_TRACK_TRAXIS_NEGX, "TRACKAXISNEGX", 0, "-X axis", ""},
      {ACT_TRACK_TRAXIS_NEGY, "TRACKAXISNEGY", 0, "-Y axis", ""},
      {ACT_TRACK_TRAXIS_NEGZ, "TRACKAXISNEGZ", 0, "-Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_up_axis_items[] = {
      {ACT_TRACK_UP_X, "UPAXISX", 0, "X axis", ""},
      {ACT_TRACK_UP_Y, "UPAXISY", 0, "Y axis", ""},
      {ACT_TRACK_UP_Z, "UPAXISZ", 0, "Z axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "EditObjectActuator", "Actuator")
      .label("Edit Object Actuator").description("Actuator used to edit objects")
      .sdna_from("bEditObjectActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Edit Object").description("The mode of the actuator")
      .update(NC_LOGIC);

  srna.add_enum("dynamic_operation")
      .sdna("dyn_operation")
      .items(prop_dyn_items)
      .label("Dynamic Operation").description("")
      .update(NC_LOGIC);

  srna.add_enum("up_axis")
      .sdna("upflag")
      .items(prop_up_axis_items)
      .label("Up Axis").description("The axis that points upward")
      .update(NC_LOGIC);

  srna.add_enum("track_axis")
      .sdna("trackflag")
      .items(prop_track_axis_items)
      .label("Track Axis").description("The axis that points to the target object")
      .update(NC_LOGIC);

  srna.add_pointer("object")
      .struct_type("Object")
      .sdna("ob")
      .editable()
      .label("Object").description("Add this Object and all its children (Object has to be hidden)")
      .update(NC_LOGIC);

  srna.add_pointer("track_object")
      .struct_type("Object")
      .sdna("ob")
      .editable()
      .label("Object").description("Track to this Object")
      .update(NC_LOGIC);

  srna.add_pointer("mesh")
      .struct_type("Mesh")
      .sdna("me")
      .editable()
      .label("Mesh").description("Replace the existing, when left blank 'Phys' will remake the existing physics mesh")
  /* note: custom set function is ONLY to avoid rna setting a user for this. */
      .funcs(nullptr, "rna_Actuator_editobject_mesh_set", nullptr, nullptr)
      .update(NC_LOGIC);

  srna.add_int("time")
      .soft_range(0, 2000).step(1)
      .label("Time").description("Duration the new Object lives or the track takes")
      .update(NC_LOGIC);

  srna.add_float("mass")
      .soft_range(0, 10000).step(1).precision(2)
      .label("Mass").description("The mass of the object")
      .update(NC_LOGIC);

  /* floats 3 Arrays*/
  srna.add_float_array("linear_velocity", 3, PROP_XYZ)
      .sdna("linVelocity")
      .soft_range(-100.0, 100.0).step(10).precision(2)
      .label("Linear Velocity").description("Velocity upon creation")
      .update(NC_LOGIC);

  srna.add_float_array("angular_velocity", 3, PROP_XYZ)
      .sdna("angVelocity")
      .soft_range(-10000.0, 10000.0).step(10).precision(2)
      .label("Angular Velocity").description("Angular velocity upon creation")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_object_duplicate")
      .sdna("flag", ACT_EDOB_ADD_OBJECT_DUPLI)
      .label("Full duplication").description("Warning: works only for the selected object (not children)")
      .default_value(false)
      .update(NC_LOGIC);

  srna.add_bool("children_recursive_suspend")
      .sdna("dyn_operation_flag", ACT_EDOB_SUSPEND_PHY_CHILDREN_RECURSIVE)
      .label("Suspend Children Dynamics").description("Apply to all children")
      .default_value(false)
      .update(NC_LOGIC);

  srna.add_bool("free_constraints")
      .sdna("dyn_operation_flag", ACT_EDOB_SUSPEND_PHY_FREE_CONSTRAINTS)
      .label("Free constraints").description("Free constraints")
      .default_value(false)
      .update(NC_LOGIC);

  srna.add_bool("children_recursive_restore")
      .sdna("dyn_operation_flag", ACT_EDOB_RESTORE_PHY_CHILDREN_RECURSIVE)
      .label("Restore Children Dynamics").description("Apply to all children")
      .default_value(false)
      .update(NC_LOGIC);

  srna.add_bool("use_local_linear_velocity")
      .sdna("localflag", ACT_EDOB_LOCAL_LINV)
      .label("L").description("Apply the transformation locally")
      .update(NC_LOGIC);

  srna.add_bool("use_local_angular_velocity")
      .sdna("localflag", ACT_EDOB_LOCAL_ANGV)
      .label("L").description("Apply the rotation locally")
      .update(NC_LOGIC);

  srna.add_bool("use_replace_display_mesh")
      .sdna_negative("flag", ACT_EDOB_REPLACE_MESH_NOGFX)
      .label("Gfx").description("Replace the display mesh")
      .update(NC_LOGIC);

  srna.add_bool("use_replace_physics_mesh")
      .sdna("flag", ACT_EDOB_REPLACE_MESH_PHYS)
      .label("Phys").description("Replace the physics mesh (triangle bounds only - compound shapes not supported)")
      .update(NC_LOGIC);

  srna.add_bool("use_3d_tracking")
      .sdna("flag", ACT_TRACK_3D)
      .label("3D").description("Enable 3D tracking")
      .update(NC_LOGIC);
}

static void rna_def_scene_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_SCENE_RESTART, "RESTART", 0, "Restart", ""},
      {ACT_SCENE_SET, "SET", 0, "Set Scene", ""},
      {ACT_SCENE_CAMERA, "CAMERA", 0, "Set Camera", ""},
      //{ACT_SCENE_REMOVE, "REMOVE", 0, "Remove Scene", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "SceneActuator", "Actuator")
      .label("Scene Actuator").description("")
      .sdna_from("bSceneActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Mode").description("")
      .update(NC_LOGIC);

  srna.add_pointer("camera")
      .struct_type("Object")
      .funcs(nullptr, nullptr, nullptr, "rna_Camera_object_poll")
      .editable()
      .label("Camera Object").description("Set this Camera (leave empty to refer to self object)")
      .update(NC_LOGIC);

  srna.add_pointer("scene")
      .struct_type("Scene")
      .editable()
      .label("Scene").description("Scene to be added/removed/paused/resumed")
      .update(NC_LOGIC);
}

static void rna_def_collection_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_COLLECTION_SUSPEND, "SUSPEND", 0, "Suspend Collection", ""},
      {ACT_COLLECTION_RESUME, "RESUME", 0, "Resume Collection", ""},
      {ACT_COLLECTION_ADD_OVERLAY, "ADD_OVERLAY", 0, "Add Overlay Collection", ""},
      {ACT_COLLECTION_REMOVE_OVERLAY, "REMOVE_OVERLAY", 0, "Remove Overlay Collection", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "CollectionActuator", "Actuator")
      .label("Collection Actuator").description("")
      .sdna_from("bCollectionActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Mode").description("")
      .update(NC_LOGIC);

  srna.add_pointer("collection")
      .struct_type("Collection")
      .editable()
      .label("Collection").description("Collection")
      .update(NC_LOGIC);

  srna.add_pointer("camera")
      .struct_type("Object")
      .editable()
      .label("Camera").description("Camera to render Overlay Collection")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_logic")
      .sdna_negative("flag", ACT_COLLECTION_SUSPEND_LOGIC)
      .label("Logic").description("Suspend/Resume Logic")
      .update(NC_LOGIC);

  srna.add_bool("use_physics")
      .sdna_negative("flag", ACT_COLLECTION_SUSPEND_PHYSICS)
      .label("Physics").description("Suspend/Resume Physics")
      .update(NC_LOGIC);

  srna.add_bool("use_render")
      .sdna_negative("flag", ACT_COLLECTION_SUSPEND_VISIBILITY)
      .label("Visibility").description("Suspend/Resume Visibility")
      .update(NC_LOGIC);
}

static void rna_def_random_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_distribution_items[] = {
      {ACT_RANDOM_BOOL_CONST, "BOOL_CONSTANT", 0, "Bool Constant", ""},
      {ACT_RANDOM_BOOL_UNIFORM, "BOOL_UNIFORM", 0, "Bool Uniform", ""},
      {ACT_RANDOM_BOOL_BERNOUILLI, "BOOL_BERNOUILLI", 0, "Bool Bernoulli", ""},
      {ACT_RANDOM_INT_CONST, "INT_CONSTANT", 0, "Int Constant", ""},
      {ACT_RANDOM_INT_UNIFORM, "INT_UNIFORM", 0, "Int Uniform", ""},
      {ACT_RANDOM_INT_POISSON, "INT_POISSON", 0, "Int Poisson", ""},
      {ACT_RANDOM_FLOAT_CONST, "FLOAT_CONSTANT", 0, "Float Constant", ""},
      {ACT_RANDOM_FLOAT_UNIFORM, "FLOAT_UNIFORM", 0, "Float Uniform", ""},
      {ACT_RANDOM_FLOAT_NORMAL, "FLOAT_NORMAL", 0, "Float Normal", ""},
      {ACT_RANDOM_FLOAT_NEGATIVE_EXPONENTIAL,
       "FLOAT_NEGATIVE_EXPONENTIAL",
       0,
       "Float Neg. Exp.",
       ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "RandomActuator", "Actuator")
      .label("Random Actuator").description("")
      .sdna_from("bRandomActuator", "data");

  srna.add_int("seed")
      .soft_range(0, 1000).step(1)
      .range(0, MAXFRAME)
      .label("Seed").description("Initial seed of the random generator, use Python for more freedom " "(choose 0 for not random)")
      .update(NC_LOGIC);

  srna.add_string("property")
      .sdna("propname")
      .label("Property").description("Assign the random value to this property")
      .update(NC_LOGIC);

  srna.add_enum("distribution")
      .items(prop_distribution_items)
      .label("Distribution").description("Choose the type of distribution")
      .update(NC_LOGIC);

  /* arguments for the distribution */
  /* int_arg_1, int_arg_2, float_arg_1, float_arg_2 */

  /* ACT_RANDOM_BOOL_CONST */
  srna.add_bool("use_always_true")
      .sdna("int_arg_1", 1)
      .label("Always True").description("Always false or always true")
      .update(NC_LOGIC);

  /* ACT_RANDOM_BOOL_UNIFORM */
  /* label => "Choose between true and false, 50% chance each" */

  /* ACT_RANDOM_BOOL_BERNOUILLI */
  srna.add_float("chance", PROP_PERCENTAGE)
      .sdna("float_arg_1")
      .range(0.0, 1.0)
      .label("Chance").description("Pick a number between 0 and 1, success if it's below this value")
      .update(NC_LOGIC);

  /* ACT_RANDOM_INT_CONST */
  srna.add_int("int_value")
      .sdna("int_arg_1")
      .soft_range(-1000, 1000).step(1)
      .label("Value").description("Always return this number")
      .update(NC_LOGIC);

  /* ACT_RANDOM_INT_UNIFORM */
  srna.add_int("int_min")
      .sdna("int_arg_1")
      .range(-1000, 1000)
      .label("Min").description("Choose a number from a range: lower boundary of the range")
      .update(NC_LOGIC);

  srna.add_int("int_max")
      .sdna("int_arg_2")
      .range(-1000, 1000)
      .label("Max").description("Choose a number from a range: upper boundary of the range")
      .update(NC_LOGIC);

  /* ACT_RANDOM_INT_POISSON */
  srna.add_float("int_mean")
      .sdna("float_arg_1")
      .range(0.01, 100.0)
      .label("Mean").description("Expected mean value of the distribution")
      .update(NC_LOGIC);

  /* ACT_RANDOM_FLOAT_CONST */
  srna.add_float("float_value")
      .sdna("float_arg_1")
      .range(0.0, 1.0)
      .label("Value").description("Always return this number")
      .update(NC_LOGIC);

  /* ACT_RANDOM_FLOAT_UNIFORM */
  srna.add_float("float_min")
      .sdna("float_arg_1")
      .range(-1000.0, 1000.0)
      .label("Min").description("Choose a number from a range: lower boundary of the range")
      .update(NC_LOGIC);

  srna.add_float("float_max")
      .sdna("float_arg_2")
      .range(-1000.0, 1000.0)
      .label("Max").description("Choose a number from a range: upper boundary of the range")
      .update(NC_LOGIC);

  /* ACT_RANDOM_FLOAT_NORMAL */
  srna.add_float("float_mean")
      .sdna("float_arg_1")
      .range(-1000.0, 1000.0)
      .label("Mean").description("A normal distribution: mean of the distribution")
      .update(NC_LOGIC);

  srna.add_float("standard_derivation")
      .sdna("float_arg_2")
      .range(-1000.0, 1000.0)
      .label("SD").description("A normal distribution: standard deviation of the distribution")
      .update(NC_LOGIC);

  /* ACT_RANDOM_FLOAT_NEGATIVE_EXPONENTIAL */
  srna.add_float("half_life_time")
      .sdna("float_arg_1")
      .range(-1000.0, 1000.0)
      .label("Half-Life Time").description("Negative exponential dropoff")
      .update(NC_LOGIC);
}

static void rna_def_message_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_body_type_items[] = {
      {ACT_MESG_MESG, "TEXT", 0, "Text", ""},
      {ACT_MESG_PROP, "PROPERTY", 0, "Property", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "MessageActuator", "Actuator")
      .label("Message Actuator").description("")
      .sdna_from("bMessageActuator", "data");

  srna.add_string("to_property")
      .sdna("toPropName")
      .label("To").description("Optional, send message to objects with this name only, or empty to broadcast")
      .update(NC_LOGIC);

  srna.add_string("subject")
      .label("Subject").description("Optional, message subject (this is what can be filtered on)")
      .update(NC_LOGIC);

  srna.add_enum("body_type")
      .sdna("bodyType")
      .items(prop_body_type_items)
      .label("Body").description("Toggle message type: either Text or a PropertyName");

  /* ACT_MESG_MESG */
  srna.add_string("body_message")
      .sdna("body")
      .label("Body").description("Optional, message body Text")
      .update(NC_LOGIC);

  /* ACT_MESG_PROP */
  srna.add_string("body_property")
      .sdna("body")
      .label("Prop Name").description("The message body will be set by the Property Value")
      .update(NC_LOGIC);
}

static void rna_def_game_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      /*		{ACT_GAME_LOAD, "LOAD", 0, "Load Game", ""}, */
      /*		{ACT_GAME_START, "START", 0, "Start Loaded Game", ""},	 */
      /*		keeping the load/start hacky for compatibility with 2.49 */
      /*		ideally we could use ACT_GAME_START again and do a do_version() */

      {ACT_GAME_LOAD, "START", 0, "Start Game From File", ""},
      {ACT_GAME_RESTART, "RESTART", 0, "Restart Game", ""},
      {ACT_GAME_QUIT, "QUIT", 0, "Quit Game", ""},
      {ACT_GAME_SAVECFG, "SAVECFG", 0, "Save bge.logic.globalDict", ""},
      {ACT_GAME_LOADCFG, "LOADCFG", 0, "Load bge.logic.globalDict", ""},
      {ACT_GAME_SCREENSHOT, "SCREENSHOT", 0, "Screenshot", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "GameActuator", "Actuator")
      .label("Game Actuator").description("")
      .sdna_from("bGameActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Game").description("")
      .update(NC_LOGIC);

  /* ACT_GAME_LOAD */
  srna.add_string("filename", PROP_FILEPATH)
      .label("File").description("The file to use, depending on the mode (e.g. the blend file to load or a destination " "for saving a screenshot) - use the \"//\" prefix for a relative path")
  /* Both modes resolve "//" against the running file (KX_ResolveGameFilePath, MakeScreenShot). */
      .path_supports_blend_relative()
      .filepath_filter_func("rna_GameActuator_filename_filter")
      .update(NC_LOGIC);
}

static void rna_def_vibration_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_mode_items[] = {{ACT_VIBRATION_PLAY, "PLAY", 0, "Play", ""},
                                               {ACT_VIBRATION_STOP, "STOP", 0, "Stop", ""},
                                               {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "VibrationActuator", "Actuator")
      .label("Vibration Actuator").description("Actuator to set vibration of a joystick")
      .sdna_from("bVibrationActuator", "data");

  srna.add_enum("mode")
      .sdna("mode")
      .items(prop_mode_items)
      .label("Vibration Mode").description("Joystick vibration mode")
      .update(NC_LOGIC);

  srna.add_int("joy_index")
      .sdna("joyindex")
      .range(0, 7)
      .label("Joystick Index").description("Joystick index")
      .update(NC_LOGIC);

  srna.add_int("joy_duration")
      .sdna("duration")
      .range(0, INT_MAX)
      .label("Duration").description("Joystick vibration duration")
      .update(NC_LOGIC);

  srna.add_float("joy_strength_left")
      .sdna("strength")
      .range(0.0, 1.0)
      .label("Strength Low Freq").description("Joystick vibration strength for low frequency motor")
      .update(NC_LOGIC);

  srna.add_float("joy_strength_right")
      .sdna("strength_right")
      .range(0.0, 1.0)
      .label("Strength High Freq").description("Joystick vibration strength for high frequency motor")
      .update(NC_LOGIC);
}

static void rna_def_visibility_actuator(BlenderRNA *brna)
{

  rna::StructBuilder srna = rna::add_struct(brna, "VisibilityActuator", "Actuator")
      .label("Visibility Actuator").description("Actuator to set visibility and occlusion of the object")
      .sdna_from("bVisibilityActuator", "data");

  srna.add_bool("use_visible")
      .sdna_negative("flag", ACT_VISIBILITY_INVISIBLE)
      .label("Visible").description("Set the objects visible (initialized from the Renders checkbox, " "in Object Properties > Visibility panel or from outliner's camera icon)")
      .update(NC_LOGIC);

  /*prop = RNA_def_property(srna, "use_occlusion", PROP_BOOLEAN, PROP_NONE)
      .sdna("flag", ACT_VISIBILITY_OCCLUSION)
      .label("Occlusion").description("Set the object to occlude objects behind it (initialized from the object type in " "physics button)")
      .update(NC_LOGIC);*/

  srna.add_bool("apply_to_children")
      .sdna("flag", ACT_VISIBILITY_RECURSIVE)
      .label("Children").description("Set all the children of this object to the same visibility/occlusion recursively")
      .update(NC_LOGIC);
}

static void rna_def_twodfilter_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_2DFILTER_ENABLED, "ENABLE", 0, "Enable Filter", ""},
      {ACT_2DFILTER_DISABLED, "DISABLE", 0, "Disable Filter", ""},
      {ACT_2DFILTER_NOFILTER, "REMOVE", 0, "Remove Filter", ""},
      //{ACT_2DFILTER_MOTIONBLUR, "MOTIONBLUR", 0, "Motion Blur", ""}, Deprecated since 0.3.0
      {ACT_2DFILTER_BLUR, "BLUR", 0, "Blur", ""},
      {ACT_2DFILTER_SHARPEN, "SHARPEN", 0, "Sharpen", ""},
      {ACT_2DFILTER_DILATION, "DILATION", 0, "Dilation", ""},
      {ACT_2DFILTER_EROSION, "EROSION", 0, "Erosion", ""},
      {ACT_2DFILTER_LAPLACIAN, "LAPLACIAN", 0, "Laplacian", ""},
      {ACT_2DFILTER_SOBEL, "SOBEL", 0, "Sobel", ""},
      {ACT_2DFILTER_PREWITT, "PREWITT", 0, "Prewitt", ""},
      {ACT_2DFILTER_GRAYSCALE, "GRAYSCALE", 0, "Gray Scale", ""},
      {ACT_2DFILTER_SEPIA, "SEPIA", 0, "Sepia", ""},
      {ACT_2DFILTER_INVERT, "INVERT", 0, "Invert", ""},
      {ACT_2DFILTER_CUSTOMFILTER, "CUSTOMFILTER", 0, "Custom Filter", ""},
      /*		{ACT_2DFILTER_NUMBER_OF_FILTERS, "", 0, "Do not use it. Sentinel", ""}, */
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "Filter2DActuator", "Actuator")
      .label("Filter 2D Actuator").description("Actuator to apply screen graphic effects")
      .sdna_from("bTwoDFilterActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Filter 2D Type").description("")
      .update(NC_LOGIC);

  srna.add_pointer("glsl_shader")
      .sdna("text")
      .struct_type("Text")
      .editable()
      .label("Script").description("")
      .update(NC_LOGIC);

  srna.add_int("filter_pass")
      .sdna("int_arg")
      .label("Pass Number").description("Set filter order")
      .range(0, 99) /*MAX_RENDER_PASS-1 */
      .update(NC_LOGIC);

  srna.add_float("motion_blur_factor")
      .sdna("float_arg")
      .label("Value").description("Motion blur factor")
      .range(0.0, 1.0)
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_motion_blur")
      .sdna_negative("flag", 1)
      .label("Enable").description("Enable/Disable Motion Blur")
      .update(NC_LOGIC);
}

static void rna_def_parent_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_PARENT_SET, "SETPARENT", 0, "Set Parent", ""},
      {ACT_PARENT_REMOVE, "REMOVEPARENT", 0, "Remove Parent", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ParentActuator", "Actuator")
      .label("Parent Actuator").description("")
      .sdna_from("bParentActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Scene").description("")
      .update(NC_LOGIC);

  srna.add_pointer("object")
      .struct_type("Object")
      .sdna("ob")
      .editable()
      .label("Parent Object").description("Set this object as parent")
      .update(NC_LOGIC);

  /* booleans */
  srna.add_bool("use_compound")
      .sdna_negative("flag", ACT_PARENT_COMPOUND)
      .label("Compound").description("Add this object shape to the parent shape " "(only if the parent shape is already compound)")
      .update(NC_LOGIC);

  srna.add_bool("use_ghost")
      .sdna_negative("flag", ACT_PARENT_GHOST)
      .label("Ghost").description("Make this object ghost while parented")
      .update(NC_LOGIC);
}

static void rna_def_state_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_STATE_SET, "SET", 0, "Set State", ""},
      {ACT_STATE_ADD, "ADD", 0, "Add State", ""},
      {ACT_STATE_REMOVE, "REMOVE", 0, "Remove State", ""},
      {ACT_STATE_CHANGE, "CHANGE", 0, "Change State", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "StateActuator", "Actuator")
      .label("State Actuator").description("Actuator to handle states")
      .sdna_from("bStateActuator", "data");

  srna.add_enum("operation")
      .sdna("type")
      .items(prop_type_items)
      .label("Operation").description("Select the bit operation on object state mask")
      .update(NC_LOGIC);

  srna.add_bool_array("states", OB_MAX_STATES, PROP_LAYER_MEMBER)
      .sdna_bitset("mask", 1 << 0)
      .label("State").description("")
      .funcs(nullptr, "rna_StateActuator_state_set");
}

static void rna_def_armature_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_ARM_RUN, "RUN", 0, "Run Armature", ""},
      {ACT_ARM_ENABLE, "ENABLE", 0, "Enable", ""},
      {ACT_ARM_DISABLE, "DISABLE", 0, "Disable", ""},
      {ACT_ARM_SETTARGET, "SETTARGET", 0, "Set Target", ""},
      {ACT_ARM_SETWEIGHT, "SETWEIGHT", 0, "Set Weight", ""},
      {ACT_ARM_SETINFLUENCE, "SETINFLUENCE", 0, "Set Influence", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "ArmatureActuator", "Actuator")
      .label("Armature Actuator").description("")
      .sdna_from("bArmatureActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Constraint Type").description("")
      .update(NC_LOGIC);

  srna.add_string("bone")
      .sdna("posechannel")
      .label("Bone").description("Bone on which the constraint is defined")
      .update(NC_LOGIC);

  srna.add_string("constraint")
      .sdna("constraint")
      .label("Constraint").description("Name of the constraint to control")
      .update(NC_LOGIC);

  srna.add_pointer("target")
      .struct_type("Object")
      .editable()
      .label("Target").description("Set this object as the target of the constraint")
      .update(NC_LOGIC);

  srna.add_pointer("secondary_target")
      .sdna("subtarget")
      .struct_type("Object")
      .editable()
      .label("Secondary Target").description("Set this object as the secondary target of the constraint " "(only IK polar target at the moment)")
      .update(NC_LOGIC);

  srna.add_float("weight")
      .sdna("weight")
      .range(0.0, 1.0)
      .label("Weight").description("Weight of this constraint")
      .update(NC_LOGIC);

  srna.add_float("influence")
      .sdna("influence")
      .range(0.0, 1.0)
      .label("Influence").description("Influence of this constraint")
      .update(NC_LOGIC);
}

static void rna_def_steering_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_STEERING_SEEK, "SEEK", 0, "Seek", ""},
      {ACT_STEERING_FLEE, "FLEE", 0, "Flee", ""},
      {ACT_STEERING_PATHFOLLOWING, "PATHFOLLOWING", 0, "Path following", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem facingaxis_items[] = {{1, "X", 0, "X", ""},
                                                      {2, "Y", 0, "Y", ""},
                                                      {3, "Z", 0, "Z", ""},
                                                      {4, "NEG_X", 0, "-X", ""},
                                                      {5, "NEG_Y", 0, "-Y", ""},
                                                      {6, "NEG_Z", 0, "-Z", ""},
                                                      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "SteeringActuator", "Actuator")
      .label("Steering Actuator").description("")
      .sdna_from("bSteeringActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Behavior").description("")
      .update(NC_LOGIC);

  srna.add_float("velocity")
      .sdna("velocity")
      .range(0.0, 1000.0)
      .label("Velocity").description("Velocity magnitude")
      .update(NC_LOGIC);

  srna.add_float("acceleration")
      .sdna("acceleration")
      .range(0.0, 1000.0)
      .label("Acceleration").description("Max acceleration")
      .update(NC_LOGIC);

  srna.add_float("turn_speed")
      .sdna("turnspeed")
      .range(0.0, 720.0)
      .label("Turn Speed").description("Max turn speed")
      .update(NC_LOGIC);

  srna.add_float("distance")
      .sdna("dist")
      .range(0.0, 1000.0)
      .label("Dist").description("Relax distance")
      .update(NC_LOGIC);

  srna.add_pointer("target")
      .struct_type("Object")
      .sdna("target")
      .editable()
      .label("Target Object").description("Target object")
      .update(NC_LOGIC);

  srna.add_bool("self_terminated")
      .sdna("flag", ACT_STEERING_SELFTERMINATED)
      .label("Self Terminated").description("Terminate when target is reached")
      .update(NC_LOGIC);

  srna.add_bool("show_visualization")
      .sdna("flag", ACT_STEERING_ENABLEVISUALIZATION)
      .label("Visualize").description("Enable debug visualization for 'Path following'")
      .update(NC_LOGIC);

  srna.add_int("update_period")
      .sdna("updateTime")
      .soft_range(-1, 100000).step(1)
      .label("Update period").description("Path update period")
      .update(NC_LOGIC);

  srna.add_pointer("navmesh")
      .struct_type("Object")
      .sdna("navmesh")
      .editable()
      .label("Navigation Mesh Object").description("Navigation mesh")
      .funcs(nullptr, "rna_SteeringActuator_navmesh_set", nullptr, nullptr)
      .update(NC_LOGIC);

  srna.add_bool("facing")
      .sdna("flag", ACT_STEERING_AUTOMATICFACING)
      .label("Facing").description("Enable automatic facing")
      .update(NC_LOGIC);

  srna.add_enum("facing_axis")
      .sdna("facingaxis")
      .items(facingaxis_items)
      .label("Axis").description("Axis for automatic facing")
      .update(NC_LOGIC);

  srna.add_bool("normal_up")
      .sdna("flag", ACT_STEERING_NORMALUP)
      .label("N").description("Use normal of the navmesh to set \"UP\" vector")
      .update(NC_LOGIC);

  srna.add_bool("lock_z_velocity")
      .sdna("flag", ACT_STEERING_LOCKZVEL)
      .label("Lock Z velocity").description("Disable simulation of linear motion along Z axis")
      .update(NC_LOGIC);

  srna.add_float("path_lerp_factor", PROP_FACTOR)
      .sdna("pathlerpfactor")
      .range(0.0f, 2.0f)
      .label("Path Lerp").description("Interpolation to smooth steering when changing paths" "or between different directions of the same path.")
      .update(NC_LOGIC);
}

static void rna_def_mouse_actuator(BlenderRNA *brna)
{

  static const EnumPropertyItem prop_type_items[] = {
      {ACT_MOUSE_VISIBILITY, "VISIBILITY", 0, "Visibility", ""},
      {ACT_MOUSE_LOOK, "LOOK", 0, "Look", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  static const EnumPropertyItem prop_object_axis_items[] = {
      {ACT_MOUSE_OBJECT_AXIS_X, "OBJECT_AXIS_X", 0, "X Axis", ""},
      {ACT_MOUSE_OBJECT_AXIS_Y, "OBJECT_AXIS_Y", 0, "Y Axis", ""},
      {ACT_MOUSE_OBJECT_AXIS_Z, "OBJECT_AXIS_Z", 0, "Z Axis", ""},
      {0, nullptr, 0, nullptr, nullptr}};

  rna::StructBuilder srna = rna::add_struct(brna, "MouseActuator", "Actuator")
      .label("Mouse Actuator").description("")
      .sdna_from("bMouseActuator", "data");

  srna.add_enum("mode")
      .sdna("type")
      .items(prop_type_items)
      .label("Mode").description("")
      .update(NC_LOGIC);

  /* Visibility */
  srna.add_bool("visible")
      .sdna("flag", ACT_MOUSE_VISIBLE)
      .label("Visible").description("Make mouse cursor visible")
      .update(NC_LOGIC);

  /* Mouse Look */
  srna.add_bool("use_axis_x")
      .sdna("flag", ACT_MOUSE_USE_AXIS_X)
      .label("Use X Axis").description("Calculate mouse movement on the X axis")
      .update(NC_LOGIC);

  srna.add_bool("use_axis_y")
      .sdna("flag", ACT_MOUSE_USE_AXIS_Y)
      .label("Use Y Axis").description("Calculate mouse movement on the Y axis")
      .update(NC_LOGIC);

  srna.add_bool("reset_x")
      .sdna("flag", ACT_MOUSE_RESET_X)
      .label("Reset").description("Reset the cursor's X position to the center of the screen space after calculating")
      .update(NC_LOGIC);

  srna.add_bool("reset_y")
      .sdna("flag", ACT_MOUSE_RESET_Y)
      .label("Reset").description("Reset the cursor's Y position to the center of the screen space after calculating")
      .update(NC_LOGIC);

  srna.add_bool("local_x")
      .sdna("flag", ACT_MOUSE_LOCAL_X)
      .label("Local").description("Apply rotation locally")
      .update(NC_LOGIC);

  srna.add_bool("local_y")
      .sdna("flag", ACT_MOUSE_LOCAL_Y)
      .label("Local").description("Apply rotation locally")
      .update(NC_LOGIC);

  srna.add_float("threshold_x")
      .sdna("threshold[0]")
      .soft_range(0, 0.5).step(1).precision(3)
      .label("Threshold").description("Amount of X motion before mouse movement will register")
      .update(NC_LOGIC);

  srna.add_float("threshold_y")
      .sdna("threshold[1]")
      .soft_range(0, 0.5).step(1).precision(3)
      .label("Threshold").description("Amount of Y motion before mouse movement will register")
      .update(NC_LOGIC);

  srna.add_enum("object_axis_x")
      .sdna("object_axis[0]")
      .items(prop_object_axis_items)
      .label("Object Axis").description("Local object axis mouse movement in the X direction will apply to")
      .update(NC_LOGIC);

  srna.add_enum("object_axis_y")
      .sdna("object_axis[1]")
      .items(prop_object_axis_items)
      .label("Object Axis").description("Local object axis mouse movement in the Y direction will apply to")
      .update(NC_LOGIC);

  srna.add_float("sensitivity_x")
      .sdna("sensitivity[0]")
      .soft_range(-100.0, 100.0).step(0.2).precision(3)
      .label("Sensitivity").description("Sensitivity of the X axis")
      .update(NC_LOGIC);

  srna.add_float("sensitivity_y")
      .sdna("sensitivity[1]")
      .soft_range(-100.0, 100.0).step(0.2).precision(3)
      .label("Sensitivity").description("Sensitivity of the Y axis")
      .update(NC_LOGIC);

  srna.add_float("min_x", PROP_ANGLE)
      .sdna("limit_x[0]")
      .soft_range(DEG2RADF(-3600.0f), 0.0).step(9).precision(3)
      .label("Min").description("Maximum negative rotation allowed by X mouse movement (0 for infinite)")
      .update(NC_LOGIC);

  srna.add_float("max_x", PROP_ANGLE)
      .sdna("limit_x[1]")
      .soft_range(0.0, DEG2RADF(3600.0f)).step(9).precision(3)
      .label("Max").description("Maximum positive rotation allowed by X mouse movement (0 for infinite)")
      .update(NC_LOGIC);

  srna.add_float("min_y", PROP_ANGLE)
      .sdna("limit_y[0]")
      .soft_range(DEG2RADF(-3600.0f), 0.0).step(9).precision(3)
      .label("Min").description("Maximum negative rotation allowed by Y mouse movement (0 for infinite)")
      .update(NC_LOGIC);

  srna.add_float("max_y", PROP_ANGLE)
      .sdna("limit_y[1]")
      .soft_range(0.0, DEG2RADF(3600.0f)).step(9).precision(3)
      .label("Max").description("Maximum positive rotation allowed by Y mouse movement (0 for infinite)")
      .update(NC_LOGIC);
}

void RNA_def_actuator(BlenderRNA *brna)
{
  rna_def_actuator(brna);

  rna_def_action_actuator(brna);
  rna_def_object_actuator(brna);
  rna_def_camera_actuator(brna);
  rna_def_sound_actuator(brna);
  rna_def_property_actuator(brna);
  rna_def_constraint_actuator(brna);
  rna_def_edit_object_actuator(brna);
  rna_def_scene_actuator(brna);
  rna_def_collection_actuator(brna);
  rna_def_random_actuator(brna);
  rna_def_message_actuator(brna);
  rna_def_game_actuator(brna);
  rna_def_vibration_actuator(brna);
  rna_def_visibility_actuator(brna);
  rna_def_twodfilter_actuator(brna);
  rna_def_parent_actuator(brna);
  rna_def_state_actuator(brna);
  rna_def_armature_actuator(brna);
  rna_def_steering_actuator(brna);
  rna_def_mouse_actuator(brna);
}

}  // namespace blender

#endif
