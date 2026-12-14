#pragma once

#include <functional>
#include <thread>
#include <unordered_map>

#include "./hud/dxvk_hud.h"

#include "../util/thread.h"

#include "../dxvk/dxvk_device.h"
#include "../dxvk/dxvk_context.h"

namespace dxvk {

  /**
   * \brief Gamma control point
   */
  struct DxvkGammaCp {
    uint16_t r, g, b, a;
  };


  /**
   * \brief Stereo presentation mode
   *
   * How the two eye layers of a stereo back
   * buffer are composed onto the swap chain.
   */
  enum class DxvkSwapchainStereoMode : uint32_t {
    None        = 0,  ///< Mono: present the given view as-is
    SideBySide  = 1,  ///< Left eye in the left half, right eye in the right half
    Left        = 2,  ///< Left eye only, full size
    Right       = 3,  ///< Right eye only, full size
    Anaglyph    = 4,  ///< Red from the left eye, green and blue from the right eye
  };


  /**
   * \brief Swap chain blitter pipeline key
   *
   * Used to look up specific pipelines.
   */
  struct DxvkSwapchainPipelineKey {
    /// Input color space. If this does not match the output color
    /// space, the input will be converted to match the output.
    VkColorSpaceKHR srcSpace = VK_COLOR_SPACE_MAX_ENUM_KHR;
    /// Source image sample count. Used to determine the shader to
    /// use, and passed to it via a spec constant.
    VkSampleCountFlagBits srcSamples = VK_SAMPLE_COUNT_FLAG_BITS_MAX_ENUM;
    /// Whether the source image uses an sRGB format. Relevant for
    /// automatic color space conversion.
    VkBool32 srcIsSrgb = VK_FALSE;
    /// Output color space.
    VkColorSpaceKHR dstSpace = VK_COLOR_SPACE_MAX_ENUM_KHR;
    /// Output image format. Used as pipeline state, but also to
    /// determine the sRGB-ness of the format.
    VkFormat dstFormat = VK_FORMAT_UNDEFINED;
    /// Bit indicating whether the input and output dimensions match.
    VkBool32 needsBlit = VK_FALSE;
    /// Bit indicating whether a gamma curve is to be applied.
    VkBool32 needsGamma = VK_FALSE;
    /// Bit indicating whether the HUD needs to be composited
    VkBool32 compositeHud = VK_FALSE;
    /// Bit indicating whether the software cursor needs to be composited
    VkBool32 compositeCursor = VK_FALSE;
    /// Color components written by the blit. Only ever narrowed
    /// for the anaglyph stereo mode, which draws one eye per mask.
    VkColorComponentFlags colorMask = VK_COLOR_COMPONENT_R_BIT
      | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    size_t hash() const {
      DxvkHashState hash;
      hash.add(uint32_t(srcSpace));
      hash.add(uint32_t(srcSamples));
      hash.add(uint32_t(srcIsSrgb));
      hash.add(uint32_t(dstSpace));
      hash.add(uint32_t(dstFormat));
      hash.add(uint32_t(needsBlit));
      hash.add(uint32_t(needsGamma));
      hash.add(uint32_t(compositeHud));
      hash.add(uint32_t(compositeCursor));
      hash.add(uint32_t(colorMask));
      return hash;
    }

    bool eq(const DxvkSwapchainPipelineKey& other) const {
      return srcSpace == other.srcSpace
          && srcSamples == other.srcSamples
          && srcIsSrgb == other.srcIsSrgb
          && dstSpace == other.dstSpace
          && dstFormat == other.dstFormat
          && needsBlit == other.needsBlit
          && needsGamma == other.needsGamma
          && compositeHud == other.compositeHud
          && compositeCursor == other.compositeCursor
          && colorMask == other.colorMask;
    }
  };


  /**
   * \brief Swap chain cursor pipeline key
   */
  struct DxvkCursorPipelineKey {
    /// Output color space.
    VkColorSpaceKHR dstSpace = VK_COLOR_SPACE_MAX_ENUM_KHR;
    /// Output image format. Used as pipeline state, but also to
    /// determine the sRGB-ness of the format.
    VkFormat dstFormat = VK_FORMAT_UNDEFINED;

    size_t hash() const {
      DxvkHashState hash;
      hash.add(uint32_t(dstSpace));
      hash.add(uint32_t(dstFormat));
      return hash;
    }

    bool eq(const DxvkCursorPipelineKey& other) const {
      return dstSpace == other.dstSpace
          && dstFormat == other.dstFormat;
    }
  };


  /**
   * \brief Swap chain blitter
   *
   * Provides common rendering code for blitting
   * rendered images to a swap chain image.
   */
  class DxvkSwapchainBlitter : public RcObject {
    
  public:

    DxvkSwapchainBlitter(
      const Rc<DxvkDevice>& device,
      const Rc<hud::Hud>&   hud);
    ~DxvkSwapchainBlitter();

    /**
     * \brief Begins recording presentation commands
     *
     * Sets up the swap chain image and all internal resources, and
     * blits the source image onto the swap chain appropriately.
     * The swap chain image will remain bound for rendering.
     * \param [in] ctx Context objects
     * \param [in] clearColor Background color
     * \param [in] dstView Swap chain image view
     * \param [in] dstRect Destination rectangle
     * \param [in] srcView Image to present
     * \param [in] srcRect Source rectangle to present
     */
    void present(
      const Rc<DxvkCommandList>&ctx,
            VkClearColorValue   clearColor,
      const Rc<DxvkImageView>&  dstView,
            VkRect2D            dstRect,
      const Rc<DxvkImageView>&  srcView,
            VkRect2D            srcRect);

    /**
     * \brief Begins recording stereo presentation commands
     *
     * Same as \ref present, but composes the two eye views of a
     * stereo back buffer onto the swap chain image according to
     * the given mode. The swap chain image is cleared once and
     * the HUD and cursor are composited once, after both eyes.
     * \param [in] ctx Context objects
     * \param [in] clearColor Background color
     * \param [in] dstView Swap chain image view
     * \param [in] dstRect Destination rectangle
     * \param [in] srcViewL Left eye view (layer 0)
     * \param [in] srcViewR Right eye view (layer 1)
     * \param [in] srcRect Source rectangle to present, per eye
     * \param [in] mode Stereo composition mode
     */
    void presentStereo(
      const Rc<DxvkCommandList>&ctx,
            VkClearColorValue   clearColor,
      const Rc<DxvkImageView>&  dstView,
            VkRect2D            dstRect,
      const Rc<DxvkImageView>&  srcViewL,
      const Rc<DxvkImageView>&  srcViewR,
            VkRect2D            srcRect,
            DxvkSwapchainStereoMode mode);

    /**
     * \brief Blits one image layer into another image layer
     *
     * Stereo fork (M2): the OpenXR hand-off for back buffers the
     * runtime image cannot take by a raw copy (R10G10B10A2_UNORM into
     * an 8-bit sRGB image, or across channel orders). One full-screen
     * draw with the present shaders: no clear, HUD or cursor; the
     * gamma ramp applies as on the present path. Both images are taken
     * to hold SDR content in VK_COLOR_SPACE_SRGB_NONLINEAR_KHR whatever
     * their \c colorSpace says (an imported runtime image has none), so
     * a non-sRGB source is decoded with the piecewise sRGB EOTF
     * (\c srgb_to_linear, dxvk_color_space.glsl) and an sRGB destination
     * is written linear and encoded by the attachment; equal encodings
     * on both sides collapse to a pass-through. The destination is left
     * in its image's default layout.
     * \param [in] ctx Command list (DxvkContext::beginExternalRendering)
     * \param [in] dstView Destination layer, a colour attachment view
     * \param [in] srcView Source layer, a sampled view; scaled if the sizes differ
     */
    void blitLayer(
      const Rc<DxvkCommandList>&ctx,
      const Rc<DxvkImageView>&  dstView,
      const Rc<DxvkImageView>&  srcView);

    /**
     * \brief Sets gamma ramp
     *
     * If the number of control points is non-zero, this
     * will create a texture containing a gamma ramp that
     * will be used for presentation.
     * \param [in] cpCount Number of control points
     * \param [in] cpData Control point data
     */
    void setGammaRamp(
            uint32_t            cpCount,
      const DxvkGammaCp*        cpData);

    /**
     * \brief Sets software cursor texture
     *
     * The cursor image is assumed to be in sRGB color space.
     * \param [in] extent Texture size, in pixels
     * \param [in] format Texture format
     * \param [in] data Texture data. Assumed to be
     *    tightly packed according to the format.
     */
    void setCursorTexture(
            VkExtent2D          extent,
            VkFormat            format,
      const void*               data);

    /**
     * \brief Sets cursor position
     *
     * If the size does not match the texture size, the
     * cursor will be rendered with a linear filter.
     * \param [in] rect Cursor rectangle, in pixels
     */
    void setCursorPos(
            VkRect2D            rect);

  private:

    struct SpecConstants {
      VkSampleCountFlagBits sampleCount;
      VkBool32 gammaBound;
      VkColorSpaceKHR srcSpace;
      VkBool32 srcIsSrgb;
      VkColorSpaceKHR dstSpace;
      VkBool32 dstIsSrgb;
      VkBool32 compositeHud;
      VkBool32 compositeCursor;
    };

    struct PushConstants {
      VkOffset2D srcOffset;
      VkExtent2D srcExtent;
      VkOffset2D dstOffset;
      VkOffset2D cursorOffset;
      VkExtent2D cursorExtent;
      uint32_t   samplerGamma;
      uint32_t   samplerCursor;
    };

    struct CursorSpecConstants {
      VkColorSpaceKHR dstSpace;
      VkBool32 dstIsSrgb;
    };

    struct CursorPushConstants {
      VkExtent2D dstExtent;
      VkOffset2D cursorOffset;
      VkExtent2D cursorExtent;
      uint32_t   sampler;
    };

    Rc<DxvkDevice>      m_device;
    Rc<hud::Hud>        m_hud;

    dxvk::mutex         m_mutex;
    Rc<DxvkBuffer>      m_gammaBuffer;
    Rc<DxvkImage>       m_gammaImage;
    Rc<DxvkImageView>   m_gammaView;
    uint32_t            m_gammaCpCount = 0;

    Rc<DxvkBuffer>      m_cursorBuffer;
    Rc<DxvkImage>       m_cursorImage;
    Rc<DxvkImageView>   m_cursorView;
    VkRect2D            m_cursorRect = { };

    Rc<DxvkSampler>     m_samplerGamma;
    Rc<DxvkSampler>     m_samplerCursorLinear;
    Rc<DxvkSampler>     m_samplerCursorNearest;

    Rc<DxvkImage>       m_hudImage;
    Rc<DxvkImageView>   m_hudRtv;
    Rc<DxvkImageView>   m_hudSrv;

    const DxvkPipelineLayout* m_blitLayout = nullptr;
    const DxvkPipelineLayout* m_cursorLayout = nullptr;

    std::unordered_map<DxvkSwapchainPipelineKey,
      VkPipeline, DxvkHash, DxvkEq> m_pipelines;

    std::unordered_map<DxvkCursorPipelineKey,
      VkPipeline, DxvkHash, DxvkEq> m_cursorPipelines;

    void presentViews(
      const Rc<DxvkCommandList>&        ctx,
            VkClearColorValue           clearColor,
      const Rc<DxvkImageView>&          dstView,
            VkRect2D                    dstRect,
      const Rc<DxvkImageView>&          srcViewL,
      const Rc<DxvkImageView>&          srcViewR,
            VkRect2D                    srcRect,
            DxvkSwapchainStereoMode     mode);

    void performDraw(
      const Rc<DxvkCommandList>&        ctx,
      const Rc<DxvkImageView>&          dstView,
            VkRect2D                    dstRect,
      const Rc<DxvkImageView>&          srcView,
            VkRect2D                    srcRect,
            VkBool32                    composite,
            VkColorComponentFlags       colorMask);

    void performDrawWithKey(
      const Rc<DxvkCommandList>&        ctx,
      const Rc<DxvkImageView>&          dstView,
            VkRect2D                    dstRect,
      const Rc<DxvkImageView>&          srcView,
            VkRect2D                    srcRect,
      const DxvkSwapchainPipelineKey&   key);

    void renderHudImage(
      const Rc<DxvkCommandList>&        ctx,
            VkExtent3D                  extent);

    void createHudImage(
            VkExtent3D                  extent);

    void destroyHudImage();

    void renderCursor(
      const Rc<DxvkCommandList>&        ctx,
      const Rc<DxvkImageView>&          dstView);

    void uploadGammaImage(
      const Rc<DxvkCommandList>&        ctx);

    void uploadCursorImage(
      const Rc<DxvkCommandList>&        ctx);

    void uploadTexture(
      const Rc<DxvkCommandList>&        ctx,
      const Rc<DxvkImage>&              image,
      const Rc<DxvkBuffer>&             buffer);

    void createSampler();

    const DxvkPipelineLayout* createBlitPipelineLayout();

    const DxvkPipelineLayout* createCursorPipelineLayout();

    VkPipeline createBlitPipeline(
      const DxvkSwapchainPipelineKey&   key);

    VkPipeline getBlitPipeline(
      const DxvkSwapchainPipelineKey&   key);

    VkPipeline createCursorPipeline(
      const DxvkCursorPipelineKey&      key);

    VkPipeline getCursorPipeline(
      const DxvkCursorPipelineKey&      key);

    static bool needsComposition(
      const Rc<DxvkImageView>&          dstView);

  };
  
}
