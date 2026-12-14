/**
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
 * Contributor(s): Mitchell Stokes, Diego Lopes, Tristan Porteries.
 *
 * ***** END GPL LICENSE BLOCK *****
 */

#include <stdlib.h>

#include "RNA_builder.hh"
#include "RNA_define.hh"

#include "DNA_property_types.h"
#include "DNA_python_proxy_types.h"
#include "rna_internal.hh"

#include "WM_types.hh"

using namespace blender;

#ifdef RNA_RUNTIME

static StructRNA *rna_PythonProxyProperty_refine(struct PointerRNA *ptr)
{
  PythonProxyProperty *pprop = (PythonProxyProperty *)ptr->data;

  switch (pprop->type) {
    case PPROP_TYPE_BOOLEAN:
      return RNA_ProxyBooleanProperty;
    case PPROP_TYPE_INT:
      return RNA_ProxyIntProperty;
    case PPROP_TYPE_FLOAT:
      return RNA_ProxyFloatProperty;
    case PPROP_TYPE_STRING:
      return RNA_ProxyStringProperty;
    case PPROP_TYPE_SET:
      return RNA_ProxySetProperty;
    case PPROP_TYPE_VEC2:
      return RNA_ProxyVector2DProperty;
    case PPROP_TYPE_VEC3:
      return RNA_ProxyVector3DProperty;
    case PPROP_TYPE_VEC4:
      return RNA_ProxyVector4DProperty;
    case PPROP_TYPE_COL3:
      return RNA_ProxyColor3Property;
    case PPROP_TYPE_COL4:
      return RNA_ProxyColor4Property;
#  define PT_DEF(name, lower, upper) \
    case PPROP_TYPE_##upper: \
      return RNA_Proxy##name##Property;
      POINTER_TYPES
#  undef PT_DEF
    default:
      return RNA_PythonProxyProperty;
  }
}

static int rna_ProxySetProperty_get(struct PointerRNA *ptr)
{
  PythonProxyProperty *pprop = (PythonProxyProperty *)(ptr->data);
  return pprop->itemval;
}

static void rna_ProxySetProperty_set(struct PointerRNA *ptr, int value)
{
  PythonProxyProperty *pprop = (PythonProxyProperty *)(ptr->data);
  pprop->itemval = value;
}

static Span<EnumPropertyItem> rna_ProxySetProperty_itemf(
    bContext * /*C*/,
    PointerRNA *ptr,
    PropertyRNA * /*prop*/,
    Vector<EnumPropertyItem> &r_items)
{
  PythonProxyProperty *pprop = (PythonProxyProperty *)(ptr->data);
  int j = 0;

  for (LinkData *link = pprop->enumval.first(); link; link = link->next, ++j) {
    EnumPropertyItem item = {0, "", 0, "", ""};
    item.value = j;
    item.identifier = (const char *)link->data;
    item.icon = 0;
    item.name = (const char *)link->data;
    item.description = "";
    r_items.append(item);
  }

  return r_items;
}
#else

namespace blender {

static void rna_def_py_proxy(BlenderRNA *brna)
{

  /* Python Proxy */
  rna::StructBuilder srna = rna::add_struct(brna, "PythonProxy", static_cast<const char *>(nullptr))
      .sdna("PythonProxy")
      .label("Python Proxy").description("");

  srna.add_string("name")
      .sdna("name")
      .label("Name").description("")
      .name_property()
      .editable(false)
      .update(NC_LOGIC);

  srna.add_string("module")
      .sdna("module")
      .label("Module").description("")
      .editable(false)
      .update(NC_LOGIC);

  RNA_define_lib_overridable(true);

  srna.add_bool("show_expanded")
      .sdna("flag", COMPONENT_SHOW)
      .label("Expanded").description("Set sensor expanded in the user interface")
      .icon(ICON_TRIA_RIGHT, 1)
      .update(NC_LOGIC);

  srna.add_collection("properties")
      .sdna("properties")
      .struct_type("PythonProxyProperty")
      .label("Properties").description("Proxy properties");

  RNA_define_lib_overridable(false);
}

static void rna_def_py_proxy_property(BlenderRNA *brna)
{

  static const EnumPropertyItem empty_items[] = {{0, "EMPTY", 0, "Empty", ""}, {0, nullptr, 0, nullptr, nullptr}};

  RNA_define_lib_overridable(true);

  /* Base Python Proxy Property */
  rna::StructBuilder srna = rna::add_struct(brna, "PythonProxyProperty", static_cast<const char *>(nullptr))
      .sdna("PythonProxyProperty")
      .label("Python Proxy Property").description("A property of a Python Proxy")
      .refine_func("rna_PythonProxyProperty_refine");

  srna.add_string("name")
      .sdna("name")
      .label("Name").description("")
      .name_property()
      .editable(false)
      .update(NC_LOGIC);

  /* Boolean */
  srna = rna::add_struct(brna, "ProxyBooleanProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Boolean Property").description("A boolean property of a Python Proxy");

  srna.add_bool("value")
      .sdna("boolval", 1)
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Int */
  srna = rna::add_struct(brna, "ProxyIntProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Integer Property").description("An integer property of a Python Proxy");

  srna.add_int("value")
      .sdna("intval")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Float */
  srna = rna::add_struct(brna, "ProxyFloatProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Float Property").description("A float property of a Python Proxy");

  srna.add_float("value")
      .sdna("floatval")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* String */
  srna = rna::add_struct(brna, "ProxyStringProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy String Property").description("A string property of a Python Proxy");

  srna.add_string("value")
      .sdna("strval")
      .maxlength(MAX_PROPSTRING)
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Set */
  srna = rna::add_struct(brna, "ProxySetProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Set Property").description("A set property of a Python Proxy");

  srna.add_enum("value")
      .items(empty_items)
      .funcs("rna_ProxySetProperty_get", "rna_ProxySetProperty_set", "rna_ProxySetProperty_itemf")
      .default_value(0)
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Vector 2D */
  srna = rna::add_struct(brna, "ProxyVector2DProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Vector 2D Property").description("A 2D vector property of a Python Proxy");

  srna.add_float_array("value", 2, PROP_COORDS)
      .sdna("vec")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Vector 3D */
  srna = rna::add_struct(brna, "ProxyVector3DProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Vector 3D Property").description("A 3D vector property of a Python Proxy");

  srna.add_float_array("value", 3, PROP_COORDS)
      .sdna("vec")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Vector 4D */
  srna = rna::add_struct(brna, "ProxyVector4DProperty", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Vector 4D Property").description("A 4D vector property of a Python Proxy");

  srna.add_float_array("value", 4, PROP_COORDS)
      .sdna("vec")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Color 3 */
  srna = rna::add_struct(brna, "ProxyColor3Property", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Color 3 Property").description("A 3 channels color property of a Python Proxy");

  srna.add_float_array("value", 3, PROP_COLOR)
      .sdna("vec")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

  /* Color 4 */
  srna = rna::add_struct(brna, "ProxyColor4Property", "PythonProxyProperty")
      .sdna("PythonProxyProperty")
      .label("Python Proxy Color 4 Property").description("A 4 channels color property of a Python Proxy");

  srna.add_float_array("value", 4, PROP_COLOR)
      .sdna("vec")
      .label("Value").description("Property value")
      .update(NC_LOGIC);

#  define PT_DEF(name, lower, upper) \
    rna::add_struct(brna, STRINGIFY(Proxy##name##Property), "PythonProxyProperty") \
      .sdna("PythonProxyProperty") \
      .label("Python Proxy" STRINGIFY(name) " Property") \
      .description(STRINGIFY(name) " property of a Python Proxy") \
      .add_pointer("value") \
        .sdna(STRINGIFY(lower)) \
        .struct_type(STRINGIFY(name)) \
        .label("Value").description("Property value") \
        .editable() \
        .update(NC_LOGIC);

  POINTER_TYPES
#  undef PT_DEF

  RNA_define_lib_overridable(false);
}

void RNA_def_py_proxy(BlenderRNA *brna)
{
  rna_def_py_proxy(brna);
  rna_def_py_proxy_property(brna);
}

}  // namespace blender

#endif /* RNA_RUNTIME */
