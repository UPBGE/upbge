/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright 2007 The Zdeno Ash Miklas. */

/** \file gameengine/VideoTexture/Texture.cpp
 *  \ingroup bgevideotex
 */

// implementation

#include "Texture.h"

#include "BKE_image.hh"
#include "BKE_image_gpu.hh"
#include "DEG_depsgraph_query.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_viewport.hh"
#ifdef WITH_PYTHON
#include "../python/gpu/gpu_py_texture.hh"
#endif

#include "ImageRender.h"
#include "KX_GameObject.h"
#include "KX_Globals.h"
#include "RAS_IPolygonMaterial.h"
#include "VideoBase.h"
#ifdef WITH_FFMPEG
#  include "VideoFFmpeg.h"
#endif

using namespace blender;

#ifdef WITH_FFMPEG
extern PyTypeObject VideoFFmpegType;
extern PyTypeObject ImageFFmpegType;
#endif
extern PyTypeObject ImageMixType;
extern PyTypeObject ImageViewportType;

static std::vector<Texture *> textures;

// macro for exception handling and logging
#define CATCH_EXCP \
  catch (Exception & exp) \
  { \
    exp.report(); \
    return nullptr; \
  }

PyObject *Texture_close(Texture *self);

Texture::Texture():
      m_imgTexture(nullptr),
      m_blTexture(nullptr),
      m_scene(nullptr),
      m_gameobj(nullptr),
      m_gpuColorTexInUse(nullptr),
      m_modifiedGPUTexture(nullptr),
      m_gpuDepthTexture(nullptr),
      m_py_color_ref(nullptr),
      m_py_depth_ref(nullptr),
      m_mipmap(false),
      m_lastClock(0.0),
      m_source(nullptr),
      m_isImageRender(false),
      m_isVideo(false),
      m_pixelBuffers{},
      m_pixelBufferIndex(0),
      m_pixelBufferSize(0),
      m_gpuFrameSerial(0),
      m_playlistIndex(0),
      m_playlistLoop(false)
{
  textures.push_back(this);
}

Texture::~Texture()
{
  // release renderer
  Py_XDECREF(m_source);
  clearPlaylist();
  // close texture
  Close();
}

void Texture::DestructFromPython()
{
  std::vector<Texture *>::iterator it = std::find(textures.begin(), textures.end(), this);
  if (it != textures.end()) {
    textures.erase(it);
  }

  EXP_PyObjectPlus::DestructFromPython();
}

std::string Texture::GetName()
{
  return "Texture";
}

void Texture::FreeAllTextures(KX_Scene *scene)
{
  for (std::vector<Texture *>::iterator it = textures.begin(); it != textures.end();) {
    Texture *texture = *it;
    if (texture->m_scene != scene) {
      ++it;
      continue;
    }

    it = textures.erase(it);
    texture->Release();
  }
}

void Texture::FreeVideoDecoders()
{
#ifdef WITH_FFMPEG
  VideoFFmpeg::releaseEngineResources();
#endif
}

void Texture::Close()
{
  if (m_blTexture) {
    m_blTexture = nullptr;
  }
  if (m_imgTexture) {
    BKE_image_set_gpu_texture_override(m_imgTexture, nullptr);
    m_imgTexture = nullptr;
  }
  if (m_py_color_ref) {
    Py_XDECREF(m_py_color_ref);
  }
  if (m_py_depth_ref) {
    Py_XDECREF(m_py_depth_ref);
  }
  if (m_gpuColorTexInUse) {
    m_gpuColorTexInUse = nullptr;
  }
  if (m_gpuDepthTexture) {
    m_gpuDepthTexture = nullptr; // ImageRender GPUViewport depth
  }
  if (m_modifiedGPUTexture) { // Videos
    GPU_texture_free(m_modifiedGPUTexture);
    m_modifiedGPUTexture = nullptr;
  }
  FreePixelBuffers();
}

void Texture::FreePixelBuffers()
{
  for (blender::GPUPixelBuffer *&buffer : m_pixelBuffers) {
    if (buffer) {
      GPU_pixel_buffer_free(buffer);
      buffer = nullptr;
    }
  }
  m_pixelBufferIndex = 0;
  m_pixelBufferSize = 0;
}

void Texture::uploadVideoFrame(const unsigned int *texture, const short size[2])
{
  const size_t needed = size_t(size[0]) * size_t(size[1]) * 4;
  if (m_pixelBufferSize != needed) {
    FreePixelBuffers();
    for (blender::GPUPixelBuffer *&buffer : m_pixelBuffers) {
      buffer = GPU_pixel_buffer_create(needed);
    }
    m_pixelBufferSize = needed;
  }

  blender::GPUPixelBuffer *buffer = m_pixelBuffers[m_pixelBufferIndex];
  void *mapped = buffer ? GPU_pixel_buffer_map(buffer) : nullptr;
  if (mapped == nullptr) {
    GPU_texture_update(m_modifiedGPUTexture, GPU_DATA_UBYTE, texture);
    return;
  }
  memcpy(mapped, texture, needed);
  GPU_pixel_buffer_unmap(buffer);
  GPU_texture_update_sub_from_pixel_buffer(
      m_modifiedGPUTexture, GPU_DATA_UBYTE, buffer, 0, 0, 0, size[0], size[1], 1);
  m_pixelBufferIndex = (m_pixelBufferIndex + 1) % PIXEL_BUFFER_COUNT;
}

void Texture::SetSource(PyImage *source)
{
  BLI_assert(source != nullptr);
  Py_XDECREF(m_source);
  Py_INCREF(source);
  m_source = source;
  // Cache whether source is ImageRender to avoid dynamic_cast in the hot path every frame.
  m_isImageRender = (dynamic_cast<ImageRender *>(source->m_imageBase) != nullptr);
  m_isVideo = (dynamic_cast<VideoBase *>(source->m_imageBase) != nullptr);
  m_gpuFrameSerial = 0;
}

// load texture
void Texture::loadTexture(unsigned int *texture,
                          short *size,
                          bool mipmap,
                          blender::gpu::TextureFormat format)
{
  // Check if the source is an ImageRender (offscreen 3D render)
  ImageRender *imr = m_isImageRender ? static_cast<ImageRender *>(m_source->m_imageBase) : nullptr;

  if (imr) {
    // For ImageRender, directly use the GPU texture from the ImageRender GPUViewport
    blender::GPUViewport *viewport = imr->GetGPUViewport();
    if (viewport && m_imgTexture && !m_gpuColorTexInUse) {
      /* Get the color texture from the ImageRender GPUViewport.This texture is
       * owned by the GPU viewport and must not be reference‑counted by the
       * Image system: Don't call BKE_image_acquire_gpu_texture!! */
      blender::gpu::Texture *gpuTex = GPU_viewport_color_texture(viewport, 0);

      // Register the override on the Image so that drawing code uses this GPU texture.
      BKE_image_set_gpu_texture_override(m_imgTexture, gpuTex);

      /* Store the pointer in m_gpuTexInUse without acquiring a new
       * reference. */
      m_gpuColorTexInUse = gpuTex;

      m_gpuDepthTexture = GPU_viewport_depth_texture(viewport);

      bool refed_color = GPU_texture_py_reference_get(m_gpuColorTexInUse) != nullptr;
      bool refed_depth = GPU_texture_py_reference_get(m_gpuDepthTexture) != nullptr;
      if (!refed_color) {
        m_py_color_ref = BPyGPUTexture_CreatePyObject(m_gpuColorTexInUse, false);
        Py_INCREF(m_py_color_ref);
      }
      if (!refed_depth) {
        m_py_depth_ref = BPyGPUTexture_CreatePyObject(m_gpuDepthTexture, false);
        Py_INCREF(m_py_depth_ref);
      }
    }
    // No need to upload a CPU buffer, return early
    return;
  }

  // For video/image sources: upload the CPU buffer to a GPU texture
  if (m_imgTexture) {
    ensureGPUTexture(size);

    // Upload the RGBA8 buffer to the GPU texture
    if (m_isVideo) {
      uploadVideoFrame(texture, size);
    }
    else {
      GPU_texture_update(m_modifiedGPUTexture, GPU_DATA_UBYTE, texture);
    }
    GPU_memory_barrier(GPU_BARRIER_TEXTURE_UPDATE);

    // Do not acquire a new reference – the texture is already owned by
    // this VideoTexture instance via m_modifiedGPUTexture.
    m_gpuColorTexInUse = m_modifiedGPUTexture;

    // Register the override on the Image. No additional refcount is taken.
    BKE_image_set_gpu_texture_override(m_imgTexture, m_modifiedGPUTexture);
  }
}

void Texture::ensureGPUTexture(const short size[2])
{
  if (m_modifiedGPUTexture && (size[0] != GPU_texture_width(m_modifiedGPUTexture) ||
                               size[1] != GPU_texture_height(m_modifiedGPUTexture)))
  {
    GPU_texture_free(m_modifiedGPUTexture);
    m_modifiedGPUTexture = nullptr;
  }
  if (!m_modifiedGPUTexture) {
    // Create the GPU texture if not already done, written by shaders for video decoded on the GPU
    m_modifiedGPUTexture = GPU_texture_create_2d("videotexture",
                                                 size[0],
                                                 size[1],
                                                 1,
                                                 blender::gpu::TextureFormat::UNORM_8_8_8_8,
                                                 GPU_TEXTURE_USAGE_SHADER_READ |
                                                     GPU_TEXTURE_USAGE_SHADER_WRITE |
                                                     GPU_TEXTURE_USAGE_ATTACHMENT,
                                                 nullptr);
    m_gpuFrameSerial = 0;
  }
}

// get pointer to material
RAS_IPolyMaterial *getMaterial(KX_GameObject *gameObj, short matID)
{
  // get pointer to texture image
  if (gameObj->GetMeshCount() > 0) {
    // get material from mesh
    RAS_MeshObject *mesh = gameObj->GetMesh(0);
    RAS_MeshMaterial *meshMat = mesh->GetMeshMaterial(matID);
    if (meshMat != nullptr && meshMat->GetBucket() != nullptr)
      // return pointer to polygon or blender material
      return meshMat->GetBucket()->GetPolyMaterial();
  }

  // otherwise material was not found
  return nullptr;
}

// get material blender::ID
short getMaterialID(PyObject *obj, const char *name)
{
  // search for material
  for (short matID = 0;; ++matID) {
    // get material
    KX_GameObject *gameObj;
    if (!ConvertPythonToGameObject(
            KX_GetActiveScene()->GetLogicManager(), obj, &gameObj, false, "")) {
      break;
    }

    RAS_IPolyMaterial *mat = getMaterial(gameObj, matID);
    // if material is not available, report that no material was found
    if (mat == nullptr)
      break;
    // if material name matches
    if (mat->GetName() == name)
      return matID;
  }
  // material was not found
  return -1;
}

// Texture object allocation
static PyObject *Texture_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
  // allocate object
  Texture *self = new Texture();

  // return allocated object
  return self->NewProxy(true);
}

ExceptionID MaterialNotAvail;
ExpDesc MaterialNotAvailDesc(MaterialNotAvail, "Texture material is not available");

ExceptionID TextureNotAvail;
ExpDesc TextureNotAvailDesc(TextureNotAvail, "Texture is not available");

// Texture object initialization
static int Texture_init(PyObject *self, PyObject *args, PyObject *kwds)
{
  if (!EXP_PROXY_PYREF(self)) {
    return -1;
  }

  Texture *tex = (Texture *)EXP_PROXY_REF(self);

  // parameters - game object with video texture
  PyObject *obj = nullptr;
  // material index
  short matID = 0;
  // Image Texture node name
  char *imageTextureName = nullptr;
  // texture object with shared texture blender::ID
  Texture *texObj = nullptr;

  static const char *kwlist[] = {"gameObj", "materialID", "ImageTextureNodeName", "textureObj", nullptr};

  // get parameters
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Ohs|O!",
                                   const_cast<char **>(kwlist),
                                   &obj,
                                   &matID,
                                   &imageTextureName,
                                   &Texture::Type,
                                   &texObj))
  {
    return -1;
  }

  KX_GameObject *gameObj = nullptr;
  if (ConvertPythonToGameObject(
          KX_GetActiveScene()->GetLogicManager(), obj, &gameObj, false, "")) {
    // process polygon material or blender material
    try {
      tex->m_gameobj = gameObj;
      tex->m_scene = gameObj->GetScene();
      // get pointer to texture image
      RAS_IPolyMaterial *mat = getMaterial(gameObj, matID);

      if (mat != nullptr && imageTextureName != nullptr) {
        // get blender material texture
        tex->m_blTexture = mat->GetTextureByNodeName(imageTextureName);
        if (!tex->m_blTexture) {
          THRWEXCP(TextureNotAvail, S_OK);
        }
        tex->m_imgTexture = tex->m_blTexture->GetImage();
      }

      // check if texture is available, if not, initialization failed
      if (tex->m_imgTexture == nullptr && tex->m_blTexture == nullptr) {
        // throw exception if initialization failed
        THRWEXCP(MaterialNotAvail, S_OK);
      }

      // if texture object is provided
      if (texObj != nullptr) {
        tex->m_mipmap = texObj->m_mipmap;
        if (texObj->m_source != nullptr)
          tex->SetSource(texObj->m_source);
      }
    }
    catch (Exception &exp) {
      exp.report();
      return -1;
    }
  }
  // initialization succeded
  return 0;
}

// close added texture
EXP_PYMETHODDEF_DOC(Texture, close, "Close dynamic texture and restore original")
{
  // restore texture
  Close();
  Py_RETURN_NONE;
}

// refresh texture
EXP_PYMETHODDEF_DOC(Texture, refresh, "Refresh texture from source")
{
  // get parameter - refresh source
  PyObject *param;
  double ts = -1.0;

  if (!PyArg_ParseTuple(args, "O|d:refresh", &param, &ts) || !PyBool_Check(param)) {
    // report error
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return nullptr;
  }
  // some trick here: we are in the business of loading a texture,
  // no use to do it if we are still in the same rendering frame.
  // We find this out by looking at the engine current clock time
  KX_KetsjiEngine *engine = KX_GetActiveEngine();
  if (engine->GetClockTime() != m_lastClock) {
    m_lastClock = engine->GetClockTime();
    // set source refresh
    bool refreshSource = (param == Py_True);
    // try to process texture from source
    try {
      // if source is available
      bool newImage = false;
      if (m_source != nullptr) {
        newImage = updateFromSource(ts);
#ifdef WITH_FFMPEG
        if (PyObject_TypeCheck(&m_source->ob_base, &VideoFFmpegType)) {
          PyImage *source = m_source;
          VideoFFmpeg *video = getFFmpeg(source);
          const bool advanced = advancePlaylist();
          /* The callbacks may change the source of the texture. */
          Py_INCREF(source);
          video->dispatchEvents(reinterpret_cast<PyObject *>(source));
          Py_DECREF(source);
          /* The next video shows its first picture in this same frame. */
          if (advanced && m_source != nullptr) {
            newImage = updateFromSource(ts) || newImage;
          }
        }
#endif
        // refresh texture source, if required
        if (refreshSource && m_source != nullptr) {
          m_source->m_imageBase->refresh();
        }
      }

      /* Add a depsgraph notifier to trigger
       * an update on next draw loop (depsgraph_last_update_ != DEG_get_update_count(depsgraph))
       * for some VideoTexture types (types which have a
       * "refresh" method), because the depsgraph has not been warned yet. */
      /* Only for a new image, so that the renderer can accumulate samples while a video shows
       * the same frame. */
      bool needs_notifier = newImage && m_source && (
#ifdef WITH_FFMPEG
                                PyObject_TypeCheck(&m_source->ob_base, &VideoFFmpegType) ||
                                PyObject_TypeCheck(&m_source->ob_base, &ImageFFmpegType) ||
#endif  // WITH_FFMPEG
                                PyObject_TypeCheck(&m_source->ob_base, &ImageMixType) ||
                                PyObject_TypeCheck(&m_source->ob_base, &ImageViewportType));
      if (needs_notifier) {
        /* This update notifier will be flushed next time
         * BKE_scene_graph_update_tagged will be called */
        DEG_id_tag_update(&m_gameobj->GetBlenderObject()->id, ID_RECALC_TRANSFORM);
      }
    }
    CATCH_EXCP;
  }
  Py_RETURN_NONE;
}

bool Texture::updateFromSource(double ts)
{
  bool newImage = false;
  VideoBase *video = m_isVideo ? static_cast<VideoBase *>(m_source->m_imageBase) : nullptr;
  short gpuSize[2];
  const bool gpuFrames = video && m_imgTexture && video->usesGPUFrames(gpuSize);
  if (gpuFrames) {
    // decoded on the GPU, converted straight into the texture
    ensureGPUTexture(gpuSize);
    const unsigned int previousSerial = m_gpuFrameSerial;
    if (video->updateGPUFrame(ts, m_modifiedGPUTexture, m_gpuFrameSerial)) {
      newImage = (m_gpuFrameSerial != previousSerial);
      m_gpuColorTexInUse = m_modifiedGPUTexture;
      BKE_image_set_gpu_texture_override(m_imgTexture, m_modifiedGPUTexture);
    }
  }
  // get texture
  unsigned int *texture = gpuFrames ? nullptr : m_source->m_imageBase->getImage(0, ts);
  // if texture is available
  if (texture != nullptr) {
    newImage = true;
    // get texture size
    short *orgSize = m_source->m_imageBase->getSize();
    // calc scaled sizes
    short size[2] = {orgSize[0], orgSize[1]};
    // load texture for rendering
    loadTexture(texture, size, m_mipmap, m_source->m_imageBase->GetInternalFormat());
  }
  return newImage;
}

void Texture::clearPlaylist()
{
  for (PyImage *video : m_playlist) {
    Py_DECREF(video);
  }
  m_playlist.clear();
  m_playlistIndex = 0;
}

bool Texture::advancePlaylist()
{
#ifdef WITH_FFMPEG
  /* A source set by the script stops the playlist. */
  if (m_playlist.empty() || m_source != m_playlist[m_playlistIndex]) {
    return false;
  }
  VideoFFmpeg *video = getFFmpeg(m_source);
  size_t next = m_playlistIndex + 1;
  if (next == m_playlist.size()) {
    if (!m_playlistLoop) {
      return false;
    }
    next = 0;
  }
  VideoFFmpeg *following = getFFmpeg(m_playlist[next]);
  if (following != video && !video->hasEnded()) {
    if (video->getStatus() == SourcePlaying) {
      /* Have the first pictures of the next one decoded before they are needed. */
      following->preroll();
    }
    return false;
  }
  if (!video->hasEnded()) {
    return false;
  }
  if (!following->preroll()) {
    if (following->getStatus() == SourceError) {
      /* Skip a video that cannot be opened. */
      m_playlistIndex = next;
      Py_INCREF(m_playlist[next]);
      Py_XDECREF(m_source);
      m_source = m_playlist[next];
    }
    /* Keep the last picture until the next one is there. */
    return false;
  }
  following->playPrerolled();
  m_playlistIndex = next;
  SetSource(m_playlist[next]);
  return true;
#else
  return false;
#endif
}

PyObject *Texture::pyattr_get_playlist(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  Texture *self = static_cast<Texture *>(self_v);
  PyObject *list = PyList_New(self->m_playlist.size());
  for (size_t i = 0; i < self->m_playlist.size(); i++) {
    Py_INCREF(self->m_playlist[i]);
    PyList_SET_ITEM(list, i, reinterpret_cast<PyObject *>(self->m_playlist[i]));
  }
  return list;
}

int Texture::pyattr_set_playlist(EXP_PyObjectPlus *self_v,
                                 const EXP_PYATTRIBUTE_DEF *attrdef,
                                 PyObject *value)
{
#ifdef WITH_FFMPEG
  Texture *self = static_cast<Texture *>(self_v);
  PyObject *videos = value ? PySequence_Tuple(value) : nullptr;
  bool valid = videos != nullptr;
  for (Py_ssize_t i = 0; valid && i < PyTuple_GET_SIZE(videos); i++) {
    valid = PyObject_TypeCheck(PyTuple_GET_ITEM(videos, i), &VideoFFmpegType);
  }
  if (!valid) {
    Py_XDECREF(videos);
    PyErr_SetString(PyExc_TypeError, "The value must be a list of VideoFFmpeg");
    return -1;
  }
  self->clearPlaylist();
  for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(videos); i++) {
    PyObject *video = PyTuple_GET_ITEM(videos, i);
    Py_INCREF(video);
    self->m_playlist.push_back(reinterpret_cast<PyImage *>(video));
  }
  Py_DECREF(videos);
  if (!self->m_playlist.empty()) {
    self->SetSource(self->m_playlist[0]);
  }
  return 0;
#else
  PyErr_SetString(PyExc_RuntimeError, "Built without FFmpeg");
  return -1;
#endif
}

PyObject *Texture::pyattr_get_playlist_loop(EXP_PyObjectPlus *self_v,
                                            const EXP_PYATTRIBUTE_DEF *attrdef)
{
  return PyBool_FromLong(static_cast<Texture *>(self_v)->m_playlistLoop);
}

int Texture::pyattr_set_playlist_loop(EXP_PyObjectPlus *self_v,
                                      const EXP_PYATTRIBUTE_DEF *attrdef,
                                      PyObject *value)
{
  if (value == nullptr || !PyBool_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return -1;
  }
  static_cast<Texture *>(self_v)->m_playlistLoop = value == Py_True;
  return 0;
}

// get gputexture
PyObject *Texture::pyattr_get_gputexture(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  Texture *self = static_cast<Texture *>(self_v);
  blender::gpu::Texture *gputex = self->m_gpuColorTexInUse;
  if (gputex) {
    return BPyGPUTexture_CreatePyObject(gputex, true);
  }
  Py_RETURN_NONE;
}

// get depth gputexture
PyObject *Texture::pyattr_get_gpu_depth_texture(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  Texture *self = static_cast<Texture *>(self_v);
  blender::gpu::Texture *gputex = self->m_gpuDepthTexture;
  if (gputex) {
    return BPyGPUTexture_CreatePyObject(gputex, true);
  }
  Py_RETURN_NONE;
}

// get mipmap value
PyObject *Texture::pyattr_get_mipmap(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  Texture *self = (Texture *)self_v;

  // return true if flag is set, otherwise false
  if (self->m_mipmap)
    Py_RETURN_TRUE;
  else
    Py_RETURN_FALSE;
}

// set mipmap value
int Texture::pyattr_set_mipmap(EXP_PyObjectPlus *self_v,
                               const EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value)
{
  Texture *self = (Texture *)self_v;

  // check parameter, report failure
  if (value == nullptr || !PyBool_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return -1;
  }
  // set mipmap
  self->m_mipmap = value == Py_True;
  // success
  return 0;
}

// get source object
PyObject *Texture::pyattr_get_source(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  Texture *self = (Texture *)self_v;

  // if source exists
  if (self->m_source != nullptr) {
    Py_INCREF(self->m_source);
    return reinterpret_cast<PyObject *>(self->m_source);
  }
  // otherwise return None
  Py_RETURN_NONE;
}

// set source object
int Texture::pyattr_set_source(EXP_PyObjectPlus *self_v,
                               const EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value)
{
  Texture *self = (Texture *)self_v;
  // check new value
  if (value == nullptr || !pyImageTypes.in(Py_TYPE(value))) {
    // report value error
    PyErr_SetString(PyExc_TypeError, "Invalid type of value");
    return -1;
  }
  PyImage *pyimg = reinterpret_cast<PyImage *>(value);
  self->SetSource(pyimg);
  ImageRender *imgRender = dynamic_cast<ImageRender *>(pyimg->m_imageBase);
  if (imgRender) {
    imgRender->SetTexture(self);
  }
  // return success
  return 0;
}

// class Texture methods
PyMethodDef Texture::Methods[] = {
    EXP_PYMETHODTABLE(Texture, close),
    EXP_PYMETHODTABLE(Texture, refresh),
    {nullptr, nullptr}  // Sentinel
};

// class Texture attributes
PyAttributeDef Texture::Attributes[] = {
    EXP_PYATTRIBUTE_RW_FUNCTION("mipmap", Texture, pyattr_get_mipmap, pyattr_set_mipmap),
    EXP_PYATTRIBUTE_RW_FUNCTION("source", Texture, pyattr_get_source, pyattr_set_source),
    EXP_PYATTRIBUTE_RW_FUNCTION("playlist", Texture, pyattr_get_playlist, pyattr_set_playlist),
    EXP_PYATTRIBUTE_RW_FUNCTION(
        "playlistLoop", Texture, pyattr_get_playlist_loop, pyattr_set_playlist_loop),
    EXP_PYATTRIBUTE_RO_FUNCTION("gpuTexture", Texture, pyattr_get_gputexture), // ImageRender AND other sources
    EXP_PYATTRIBUTE_RO_FUNCTION("gpuDepthTexture", Texture, pyattr_get_gpu_depth_texture), // ImageRender only
    EXP_PYATTRIBUTE_NULL};

// class Texture declaration
PyTypeObject Texture::Type = {PyVarObject_HEAD_INIT(nullptr, 0) "VideoTexture.Texture",
                              sizeof(EXP_PyObjectPlus_Proxy),
                              0,
                              py_base_dealloc,
                              0,
                              0,
                              0,
                              0,
                              py_base_repr,
                              0,
                              0,
                              0,
                              0,
                              0,
                              0,
                              0,
                              0,
                              &imageBufferProcs,
                              Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
                              0,
                              0,
                              0,
                              0,
                              0,
                              0,
                              0,
                              Methods,
                              0,
                              0,
                              &EXP_PyObjectPlus::Type,
                              0,
                              0,
                              0,
                              0,
                              (initproc)Texture_init,
                              0,
                              Texture_new};
