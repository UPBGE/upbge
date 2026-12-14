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
 * The Original Code is Copyright (C) 2010 Blender Foundation.
 * All rights reserved.
 *
 *
 * Contributor(s):
 *
 * ***** END GPL LICENSE BLOCK *****
 */

/** \file blender/makesrna/intern/rna_actuator_api.c
 *  \ingroup RNA
 */

#include <stdio.h>
#include <stdlib.h>

#include "RNA_define.hh"
#include "WM_types.hh"

#include "rna_internal.hh" /* own include */

#ifdef RNA_RUNTIME

#  include "BKE_sca.hh"
#  include "DNA_actuator_types.h"
#  include "DNA_controller_types.h"

namespace blender {

static void rna_Actuator_link(bActuator *act, bController *cont)
{
  BKE_sca_link_logicbricks(
      (void **)&act, (void ***)&(cont->links), &cont->totlinks, sizeof(bActuator *));
}

static void rna_Actuator_unlink(bActuator *act, bController *cont)
{
  BKE_sca_unlink_logicbricks((void **)&act, (void ***)&(cont->links), &cont->totlinks);
}

}  // namespace blender

#else

namespace blender {

void RNA_api_actuator(rna::StructBuilder srna)
{
  rna::FunctionBuilder func = srna.add_function("link", "rna_Actuator_link");
  func.description("Link the actuator to a controller");
  func.add_pointer("controller")
      .struct_type("Controller")
      .label("")
      .description("Controller to link to")
      .required()
      .update(NC_LOGIC);

  func = srna.add_function("unlink", "rna_Actuator_unlink");
  func.description("Unlink the actuator from a controller");
  func.add_pointer("controller")
      .struct_type("Controller")
      .label("")
      .description("Controller to unlink from")
      .required()
      .update(NC_LOGIC);
}

}  // namespace blender

#endif
