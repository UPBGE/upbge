/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright 2007 The Zdeno Ash Miklas. */

/** \file VideoTexture/Texture.h
 *  \ingroup bgevideotex
 */

#pragma once

#include <vector>

#include "DNA_image_types.h"

#include "EXP_Value.h"
#include "Exception.h"
#include "ImageBase.h"

#include "../imbuf/IMB_imbuf.hh"

namespace blender {
struct GPUPixelBuffer;
}  // namespace blender
namespace blender::gpu {
class Texture;
}  // namespace blender::gpu

class BL_Texture;
class RAS_IPolyMaterial;
class KX_Scene;
class KX_GameObject;

// type Texture declaration
class Texture : public EXP_Value {
  Py_Header protected : virtual void DestructFromPython();

 public:
  // texture image for game materials
  blender::Image *m_imgTexture;

  // texture for blender materials
  BL_Texture *m_blTexture;

  KX_Scene *m_scene;
  KX_GameObject *m_gameobj;
  blender::gpu::Texture *m_gpuColorTexInUse; // For ImageRender AND other sources
  blender::gpu::Texture *m_modifiedGPUTexture;

  blender::gpu::Texture *m_gpuDepthTexture; // For ImageRender only (GPUViewport depth texture)

  void *m_py_color_ref;
  void *m_py_depth_ref;

  // use mipmapping
  bool m_mipmap;

  // last refresh
  double m_lastClock;

  // image source
  PyImage *m_source;

  // cached result of dynamic_cast<ImageRender*>
  bool m_isImageRender;
  // cached result of dynamic_cast<VideoBase*>
  bool m_isVideo;

  /* Staging buffers for video frames decoded on the CPU. One is written per new frame, they are
   * rotated so a buffer still read by an earlier frame in flight is not overwritten. */
  static constexpr int PIXEL_BUFFER_COUNT = 3;
  blender::GPUPixelBuffer *m_pixelBuffers[PIXEL_BUFFER_COUNT];
  int m_pixelBufferIndex;
  size_t m_pixelBufferSize;

  // frame of a video decoded on the GPU that m_modifiedGPUTexture holds
  unsigned int m_gpuFrameSerial;

  /* Videos played one after another, source is the current one. */
  std::vector<PyImage *> m_playlist;
  size_t m_playlistIndex;
  bool m_playlistLoop;

  Texture();
  virtual ~Texture();

  void clearPlaylist();
  /// prepare the next video of the playlist, true when it became the source
  bool advancePlaylist();
  /// picture of the source into the texture, true when it is a new one
  bool updateFromSource(double ts);

  virtual std::string GetName();

  void Close();
  void FreePixelBuffers();
  void ensureGPUTexture(const short size[2]);
  void uploadVideoFrame(const unsigned int *texture, const short size[2]);
  void SetSource(PyImage *source);

  // load texture
  void loadTexture(unsigned int *texture,
                   short *size,
                   bool mipmap,
                   blender::gpu::TextureFormat format);

  static void FreeAllTextures(KX_Scene *scene);
  // close what uses the GPU outside of the textures, at engine exit
  static void FreeVideoDecoders();

  EXP_PYMETHOD_DOC(Texture, close);
  EXP_PYMETHOD_DOC(Texture, refresh);

  static PyObject *pyattr_get_mipmap(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_mipmap(EXP_PyObjectPlus *self_v,
                               const EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value);
  static PyObject *pyattr_get_source(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_source(EXP_PyObjectPlus *self_v,
                               const EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value);
  static PyObject *pyattr_get_playlist(EXP_PyObjectPlus *self_v,
                                       const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_playlist(EXP_PyObjectPlus *self_v,
                                 const EXP_PYATTRIBUTE_DEF *attrdef,
                                 PyObject *value);
  static PyObject *pyattr_get_playlist_loop(EXP_PyObjectPlus *self_v,
                                            const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_playlist_loop(EXP_PyObjectPlus *self_v,
                                      const EXP_PYATTRIBUTE_DEF *attrdef,
                                      PyObject *value);
  static PyObject *pyattr_get_gputexture(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_gpu_depth_texture(EXP_PyObjectPlus *self_v,
                                          const EXP_PYATTRIBUTE_DEF *attrdef);
};

// get material
RAS_IPolyMaterial *getMaterial(KX_GameObject *gameObj, short matID);

// get material index
short getMaterialID(PyObject *obj, const char *name);

// Exceptions
extern ExceptionID MaterialNotAvail;
extern ExceptionID TextureNotAvail;
