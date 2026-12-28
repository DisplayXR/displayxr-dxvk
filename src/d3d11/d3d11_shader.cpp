#include <optional>
#include <utility>

#include <dxbc/dxbc_container.h>
#include <dxbc/dxbc_interface.h>
#include <dxbc/dxbc_parser.h>

#include "d3d11_device.h"
#include "d3d11_shader.h"

namespace dxvk {

  class D3D11ShaderConverter : public DxvkIrShaderConverter {

  public:

    D3D11ShaderConverter(
      const DxvkShaderHash&         ShaderKey,
      const DxvkIrShaderCreateInfo& ModuleInfo,
      const void*                   pShaderBytecode,
            size_t                  BytecodeLength,
            bool                    LowerIcb)
    : m_key(ShaderKey), m_info(ModuleInfo), m_lowerIcb(LowerIcb) {
      m_dxbc.resize(BytecodeLength);
      std::memcpy(m_dxbc.data(), pShaderBytecode, BytecodeLength);
    }

    ~D3D11ShaderConverter() { }

    void convertShader(
            dxbc_spv::ir::Builder&    builder) {
      auto debugName = m_key.toString();

      dxbc_spv::dxbc::Converter::Options options = { };
      options.name = debugName.c_str();
      options.includeDebugNames = true;
      options.boundCheckShaderIo = true;
      options.lowerIcb = m_lowerIcb;
      options.icbRegisterSpace = 0u;
      options.icbRegisterIndex = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
      options.classInstanceRegisterSpace = 0u;
      options.classInstanceRegisterIndex = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT + 1u;
      options.limitTessFactor = true;

      dxbc_spv::dxbc::Container container(m_dxbc.data(), m_dxbc.size());

      dxbc_spv::dxbc::ShaderInfo shaderInfo =
        dxbc_spv::dxbc::Parser(container.getCodeChunk()).getShaderInfo();

      dxbc_spv::dxbc::Converter converter(std::move(container), options);

      // Determine whether to create a regular shader or a pass-through GS
      auto dstIsGs = m_key.stage() == VK_SHADER_STAGE_GEOMETRY_BIT;
      auto srcIsGs = shaderInfo.getType() == dxbc_spv::dxbc::ShaderType::eGeometry;

      if (dstIsGs && !srcIsGs) {
        if (!converter.createPassthroughGs(builder))
          throw DxvkError(str::format("Failed to create pass-through geometry shader: ", m_key.toString()));
      } else {
        if (!converter.convertShader(builder))
          throw DxvkError(str::format("Failed to convert shader: ", m_key.toString()));

        lowerBuiltIns(builder);
      }

      // Applies to pass-through geometry shaders as well, since those
      // may be the last pre-rasterization stage of a stream-out draw.
      if (m_info.options.flags.test(DxvkShaderCompileFlag::StereoShift))
        lowerStereoShift(builder, m_info.options.flags.test(DxvkShaderCompileFlag::StereoLayer));
    }

    uint32_t determineResourceIndex(
            dxbc_spv::ir::ShaderStage stage,
            dxbc_spv::ir::ScalarType  type,
            uint32_t                  regSpace,
            uint32_t                  regIndex) const {
      switch (type) {
        case dxbc_spv::ir::ScalarType::eSampler:
          return D3D11ShaderResourceMapping::computeSamplerBinding(stage, regIndex);
        case dxbc_spv::ir::ScalarType::eCbv:
          return D3D11ShaderResourceMapping::computeCbvBinding(stage, regIndex);
        case dxbc_spv::ir::ScalarType::eSrv:
          return D3D11ShaderResourceMapping::computeSrvBinding(stage, regIndex);
        case dxbc_spv::ir::ScalarType::eUav:
          return D3D11ShaderResourceMapping::computeUavBinding(stage, regIndex);
        case dxbc_spv::ir::ScalarType::eUavCounter:
          return D3D11ShaderResourceMapping::computeUavCounterBinding(stage, regIndex);
        default:
          return -1u;
      }
    }

    void dumpSource(const std::string& path) const {
      std::ofstream file(str::topath(str::format(path, "/", m_key.toString(), ".dxbc").c_str()).c_str(), std::ios_base::trunc | std::ios_base::binary);
      file.write(reinterpret_cast<const char*>(m_dxbc.data()), m_dxbc.size());
    }

    std::string getDebugName() const {
      return m_key.toString();
    }

  private:

    std::vector<uint8_t> m_dxbc;

    DxvkShaderHash          m_key;
    DxvkIrShaderCreateInfo  m_info;

    bool                    m_lowerIcb = false;

    struct BuiltInInfo {
      dxbc_spv::ir::BuiltIn builtIn;
      dxbc_spv::ir::BasicType type;
      const char* name;
    };

    static void lowerBuiltIns(dxbc_spv::ir::Builder& builder) {
      using namespace dxbc_spv;

      // Nothing to do for compute, our speshul built-ins are
      // only used in graphics pipelines.
      auto [entryPoint, shaderStage] = findEntryPoint(builder);

      ir::SsaDef pushData = {};
      ir::SsaDef specSampleCount = {};

      switch (shaderStage) {
        case ir::ShaderStage::eHull: {
          pushData = builder.add(ir::Op::DclPushData(
            ir::ScalarType::eF32, entryPoint, 0u, shaderStage));
          builder.add(ir::Op::DebugName(pushData, "maxTessFactor"));
        } break;

        case ir::ShaderStage::ePixel: {
          specSampleCount = builder.add(ir::Op::DclSpecConstant(
            ir::ScalarType::eU32, entryPoint, 0u, 0u));
          builder.add(ir::Op::DebugName(specSampleCount, "vRasterizer"));
        } break;

        default:
          return;
      }

      // Gather built-in inputs
      small_vector<ir::SsaDef, 32u> inputs;

      for (auto iter = builder.getDeclarations().first;
                iter != builder.getDeclarations().second; iter++) {
        if (iter->getOpCode() == ir::OpCode::eDclInputBuiltIn)
          inputs.push_back(iter->getDef());
      }

      // Rewrite input loads as push data loads
      for (auto inputDef : inputs) {
        const auto& inputOp = builder.getOp(inputDef);

        auto builtIn = ir::BuiltIn(inputOp.getOperand(inputOp.getFirstLiteralOperandIndex()));

        switch (builtIn) {
          case ir::BuiltIn::eSampleCount: {
            dxbc_spv_assert(specSampleCount);
            rewriteBuiltIn(builder, inputDef, specSampleCount);
          } break;

          case ir::BuiltIn::eTessFactorLimit: {
            dxbc_spv_assert(pushData);
            rewriteBuiltIn(builder, inputDef, pushData);
          } break;

          default:
            break;
        }
      }
    }

    struct StereoPositionOutput {
      dxbc_spv::ir::SsaDef def;
      uint32_t stream;
    };

    struct StereoShiftInfo {
      dxbc_spv::ir::SsaDef paramData;
      dxbc_spv::ir::SsaDef stageData;
      dxbc_spv::ir::SsaDef viewIndex;
      /// Layer output for the layered replay, null if not routed
      dxbc_spv::ir::SsaDef layer;
      /// Whether the shader wrote the layer itself before
      bool layerFromShader = false;
    };

    static void lowerStereoShift(dxbc_spv::ir::Builder& builder, bool layered) {
      using namespace dxbc_spv;

      auto [entryPoint, shaderStage] = findEntryPoint(builder);

      // Only stages that can run last before rasterization export a
      // position that needs to be shifted. Hull shaders never do.
      if (shaderStage != ir::ShaderStage::eVertex
       && shaderStage != ir::ShaderStage::eDomain
       && shaderStage != ir::ShaderStage::eGeometry)
        return;

      // Gather position outputs. Geometry shaders may declare one per stream.
      small_vector<StereoPositionOutput, 4u> positions;
      ir::SsaDef layerDecl = { };

      for (auto iter = builder.getDeclarations().first;
                iter != builder.getDeclarations().second; iter++) {
        if (iter->getOpCode() != ir::OpCode::eDclOutputBuiltIn)
          continue;

        auto literalIndex = iter->getFirstLiteralOperandIndex();
        auto builtIn = ir::BuiltIn(iter->getOperand(literalIndex));

        if (builtIn == ir::BuiltIn::eLayerIndex) {
          bool rasterStream = iter->getOperandCount() <= literalIndex + 1u
            || uint32_t(iter->getOperand(literalIndex + 1u)) == 0u;

          if (rasterStream)
            layerDecl = iter->getDef();
        }

        if (builtIn != ir::BuiltIn::ePosition)
          continue;

        auto& e = positions.emplace_back();
        e.def = iter->getDef();
        e.stream = iter->getOperandCount() > literalIndex + 1u
          ? uint32_t(iter->getOperand(literalIndex + 1u))
          : 0u;
      }

      // Nothing to do if the shader does not write a position at all,
      // e.g. a vertex shader that only feeds stream output.
      if (positions.empty())
        return;

      // The position is written one component at a time, so the shift
      // cannot be folded into the individual stores. Instead, patch the
      // output right before the vertex is committed, i.e. before each
      // return in the main function, or before each emit in a GS.
      auto mainFunction = ir::SsaDef(builder.getOp(entryPoint).getOperand(0u));

      small_vector<std::pair<ir::SsaDef, uint32_t>, 16u> insertPoints;

      for (auto iter = builder.iter(mainFunction); iter != builder.end(); iter++) {
        if (iter->getOpCode() == ir::OpCode::eFunctionEnd)
          break;

        if (shaderStage == ir::ShaderStage::eGeometry) {
          if (iter->getOpCode() == ir::OpCode::eEmitVertex)
            insertPoints.push_back(std::make_pair(iter->getDef(), uint32_t(iter->getOperand(0u))));
        } else {
          if (iter->getOpCode() == ir::OpCode::eReturn)
            insertPoints.push_back(std::make_pair(iter->getDef(), 0u));
        }
      }

      if (insertPoints.empty())
        return;

      StereoShiftInfo info = { };

      // Stereo parameters live in the shared push data block, right after
      // the built-in dword that the backend places at offset 0. An empty
      // stage mask marks the declaration as shared, see defineBuiltInPushData.
      // Layout must match D3D11StereoPushData: {sepL, sepR, convergence,
      // sepY, dc, mode}, 24 bytes at offset 4 of the 32-byte block.
      ir::Type paramType = { };
      paramType.addStructMember(ir::ScalarType::eF32);
      paramType.addStructMember(ir::ScalarType::eF32);
      paramType.addStructMember(ir::ScalarType::eF32);
      paramType.addStructMember(ir::ScalarType::eF32);
      paramType.addStructMember(ir::ScalarType::eF32);
      paramType.addStructMember(ir::ScalarType::eU32);
      paramType.addStructMember(ir::ScalarType::eF32);

      info.paramData = builder.add(ir::Op::DclPushData(paramType,
        entryPoint, D3D11StereoPushDataOffset, ir::ShaderStageMask()));
      builder.add(ir::Op::DebugName(info.paramData, "stereo"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 0u, "sepL"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 1u, "sepR"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 2u, "convergence"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 3u, "sepY"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 4u, "dc"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 5u, "mode"));
      builder.add(ir::Op::DebugMemberName(info.paramData, 6u, "backRatio"));

      // The "last pre-rasterization stage" flag goes into this stage's
      // local block at offset 0, same as maxTessFactor for hull shaders.
      info.stageData = builder.add(ir::Op::DclPushData(
        ir::ScalarType::eU32, entryPoint, 0u, shaderStage));
      builder.add(ir::Op::DebugName(info.stageData, "stereoApplyShift"));

      // View index of the current multiview invocation
      info.viewIndex = builder.add(ir::Op::DclInputBuiltIn(
        ir::ScalarType::eU32, entryPoint, ir::BuiltIn::eViewIndex));
      builder.add(ir::Op::DebugName(info.viewIndex, "vViewIndex"));

      if (layered) {
        // Layered replay: the eye's layer is added to the layer the shader
        // routes to (0 for any non-array target), so mono passes keep the
        // shader's own value, the push bit being 0 there.
        info.layerFromShader = bool(layerDecl);
        info.layer = layerDecl;

        if (!info.layer) {
          info.layer = shaderStage == ir::ShaderStage::eGeometry
            ? builder.add(ir::Op::DclOutputBuiltIn(ir::ScalarType::eU32, entryPoint, ir::BuiltIn::eLayerIndex, 0u))
            : builder.add(ir::Op::DclOutputBuiltIn(ir::ScalarType::eU32, entryPoint, ir::BuiltIn::eLayerIndex));
          builder.add(ir::Op::DebugName(info.layer, "oStereoLayer"));
        }
      }

      for (const auto& point : insertPoints) {
        for (const auto& position : positions) {
          if (position.stream == point.second)
            emitStereoShift(builder, point.first, position.def, info);
        }

        if (info.layer && point.second == 0u)
          emitStereoLayer(builder, point.first, info);
      }
    }

    // Whatever this stage or emitStereoShift emits is stored in the
    // on-disk shader cache: after a change here, raise the stage number
    // in CacheVersion (dxvk_shader_cache.cpp).
    static void emitStereoLayer(
            dxbc_spv::ir::Builder&    builder,
            dxbc_spv::ir::SsaDef      ref,
      const StereoShiftInfo&          info) {
      using namespace dxbc_spv;

      // layer (+)= (stageData >> 1) & 1
      auto stageData = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eU32, info.stageData, ir::SsaDef()));
      auto eye = builder.addBefore(ref, ir::Op::UShr(
        ir::ScalarType::eU32, stageData, builder.makeConstant(1u)));
      eye = builder.addBefore(ref, ir::Op::IAnd(
        ir::ScalarType::eU32, eye, builder.makeConstant(1u)));

      if (info.layerFromShader) {
        auto layer = builder.addBefore(ref, ir::Op::OutputLoad(
          ir::ScalarType::eU32, info.layer, ir::SsaDef()));
        eye = builder.addBefore(ref, ir::Op::IAdd(
          ir::ScalarType::eU32, layer, eye));
      }

      builder.addBefore(ref, ir::Op::OutputStore(
        info.layer, ir::SsaDef(), eye));
    }

    static void emitStereoShift(
            dxbc_spv::ir::Builder&    builder,
            dxbc_spv::ir::SsaDef      ref,
            dxbc_spv::ir::SsaDef      position,
      const StereoShiftInfo&          info) {
      using namespace dxbc_spv;

      // sep = applyShift ? (viewIndex == 0 ? sepL : sepR) : 0
      auto applyShift = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eU32, info.stageData, ir::SsaDef()));
      // Bit 0 = apply the shift, bit 1 = eye layer (layered replay),
      // bit 2 = a view buffer already sheared about w = convergence
      auto followDepth = builder.addBefore(ref, ir::Op::IAnd(
        ir::ScalarType::eU32, applyShift, builder.makeConstant(4u)));
      auto follow = builder.addBefore(ref, ir::Op::INe(
        ir::ScalarType::eBool, followDepth, builder.makeConstant(0u)));
      // bit 3 = background draw
      auto backBit = builder.addBefore(ref, ir::Op::IAnd(
        ir::ScalarType::eU32, applyShift, builder.makeConstant(8u)));
      auto back = builder.addBefore(ref, ir::Op::INe(
        ir::ScalarType::eBool, backBit, builder.makeConstant(0u)));
      // bit 4 = the draw's submitted depth is pinned to the far value
      auto farBit = builder.addBefore(ref, ir::Op::IAnd(
        ir::ScalarType::eU32, applyShift, builder.makeConstant(16u)));
      auto farPinned = builder.addBefore(ref, ir::Op::INe(
        ir::ScalarType::eBool, farBit, builder.makeConstant(0u)));
      applyShift = builder.addBefore(ref, ir::Op::IAnd(
        ir::ScalarType::eU32, applyShift, builder.makeConstant(1u)));
      auto apply = builder.addBefore(ref, ir::Op::INe(
        ir::ScalarType::eBool, applyShift, builder.makeConstant(0u)));

      auto viewIndex = builder.addBefore(ref, ir::Op::InputLoad(
        ir::ScalarType::eU32, info.viewIndex, ir::SsaDef()));
      auto isLeft = builder.addBefore(ref, ir::Op::IEq(
        ir::ScalarType::eBool, viewIndex, builder.makeConstant(0u)));

      auto sepL = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(0u)));
      auto sepR = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(1u)));
      auto convergence = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(2u)));
      auto sepY = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(3u)));
      auto dc = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(4u)));
      auto mode = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eU32, info.paramData, builder.makeConstant(5u)));

      auto sep = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, isLeft, sepL, sepR));
      auto sepEye = sep;
      auto sepYEye = sepY;
      sep = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, apply, sep, builder.makeConstant(0.0f)));
      sepY = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, apply, sepY, builder.makeConstant(0.0f)));

      // pos.x += sep * (pos.w - w_c), pos.y += sepY * (pos.w - w_c), in clip space
      auto x = builder.addBefore(ref, ir::Op::OutputLoad(
        ir::ScalarType::eF32, position, builder.makeConstant(0u)));
      auto z = builder.addBefore(ref, ir::Op::OutputLoad(
        ir::ScalarType::eF32, position, builder.makeConstant(2u)));
      auto w = builder.addBefore(ref, ir::Op::OutputLoad(
        ir::ScalarType::eF32, position, builder.makeConstant(3u)));

      // Orthographic output (w == 1: full-screen quads, UI, sprites) has
      // no perspective depth to shift by. The classic automatic-stereo
      // rule treats it as 2D and leaves it at the screen plane.
      auto isPerspective = builder.addBefore(ref, ir::Op::FNe(
        ir::ScalarType::eBool, w, builder.makeConstant(1.0f)));
      sep = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, isPerspective, sep, builder.makeConstant(0.0f)));
      sepY = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, isPerspective, sepY, builder.makeConstant(0.0f)));

      // Convergence depth w_c by plane mode (M3-AUTOCONV-DESIGN.md,
      // section 2). Any projective depth is affine in 1/w, so a plane
      // given as a depth-buffer value dc maps to w_c without knowing
      // the near or far plane:
      //   mode 1 (reverse-Z, clip z = n):       w_c = z / dc
      //   mode 2 (forward-Z, clip z = w - n):   w_c = (z - w) / (dc - 1)
      // Degenerate planes (dc <= 0, or dc == 1 in mode 2) fall back
      // to the explicit convergence of mode 0. The unselected
      // divisions may produce inf or NaN, which is harmless.
      auto dcPositive = builder.addBefore(ref, ir::Op::FGt(
        ir::ScalarType::eBool, dc, builder.makeConstant(0.0f)));
      auto dcNotOne = builder.addBefore(ref, ir::Op::FNe(
        ir::ScalarType::eBool, dc, builder.makeConstant(1.0f)));

      auto isReverseZ = builder.addBefore(ref, ir::Op::IEq(
        ir::ScalarType::eBool, mode, builder.makeConstant(1u)));
      isReverseZ = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, isReverseZ, dcPositive));

      auto isForwardZ = builder.addBefore(ref, ir::Op::IEq(
        ir::ScalarType::eBool, mode, builder.makeConstant(2u)));
      isForwardZ = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, isForwardZ, dcPositive));
      isForwardZ = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, isForwardZ, dcNotOne));

      auto wcReverseZ = builder.addBefore(ref, ir::Op::FDiv(
        ir::ScalarType::eF32, z, dc));

      auto zMinusW = builder.addBefore(ref, ir::Op::FSub(
        ir::ScalarType::eF32, z, w));
      auto dcMinusOne = builder.addBefore(ref, ir::Op::FSub(
        ir::ScalarType::eF32, dc, builder.makeConstant(1.0f)));
      auto wcForwardZ = builder.addBefore(ref, ir::Op::FDiv(
        ir::ScalarType::eF32, zMinusW, dcMinusOne));

      auto wc = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, isForwardZ, wcForwardZ, convergence));
      wc = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, isReverseZ, wcReverseZ, wc));

      auto depth = builder.addBefore(ref, ir::Op::FSub(
        ir::ScalarType::eF32, w, wc));
      auto shifted = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sep, depth, x));

      // A patched view buffer (option A) put the eye offset into the
      // game's own matrices: sep * (w - w_p), with w_p the plane's depth
      // for that camera, passed as the convergence. That assumes the
      // vertex is as far away as its w says. A shader that draws a sky or
      // a backdrop as a small shell around the camera and pins its depth
      // to the far plane says otherwise, and the depth value is what the
      // game shows the depth test, so the offset follows it: the stage
      // adds sep * (w_p - w_c), which makes the total sep * (w - w_c) as
      // for every other draw. Reverse-Z only (the patch knows no other
      // plane), perspective output only.
      follow = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, follow, isReverseZ));
      follow = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, follow, isPerspective));

      auto rest = builder.addBefore(ref, ir::Op::FSub(
        ir::ScalarType::eF32, convergence, wcReverseZ));
      rest = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, follow, rest, builder.makeConstant(0.0f)));
      shifted = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sepEye, rest, shifted));

      // Background draws: drawn into a freshly cleared depth buffer without
      // writing depth, so everything drawn after covers them whatever
      // their own depth says. Stereo keeps that order: such a vertex comes
      // out no nearer than the farthest of the scene, at the depth
      // w_c / backRatio. Offset sep * (w - w_c) becomes
      // sep * max(w - w_c, w - backRatio * w), i.e. plus
      // sep * max(0, w_c - backRatio * w). Only where the offset is about
      // w_c: the clip-space shift, or a view buffer corrected above.
      auto backRatio = builder.addBefore(ref, ir::Op::PushDataLoad(
        ir::ScalarType::eF32, info.paramData, builder.makeConstant(6u)));
      auto backOn = builder.addBefore(ref, ir::Op::FGt(
        ir::ScalarType::eBool, backRatio, builder.makeConstant(0.0f)));
      back = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, back, backOn));
      back = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, back, isPerspective));
      auto aboutPlane = builder.addBefore(ref, ir::Op::BOr(
        ir::ScalarType::eBool, apply, follow));
      back = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, back, aboutPlane));

      // Far-pinned draws: the game submits the far plane for every pixel,
      // so the draw is infinitely far whatever w its vertices carry. It
      // gets the offset of infinity under the current plane and strength,
      // sep * w: the floor above with the far end at infinity (ratio 0).
      // The context sets the bit only where the offset is about w_c.
      farPinned = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, farPinned, isPerspective));
      backRatio = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, farPinned, builder.makeConstant(0.0f), backRatio));
      back = builder.addBefore(ref, ir::Op::BOr(
        ir::ScalarType::eBool, back, farPinned));

      auto gap = builder.addBefore(ref, ir::Op::FMul(
        ir::ScalarType::eF32, backRatio, w));
      gap = builder.addBefore(ref, ir::Op::FSub(
        ir::ScalarType::eF32, wc, gap));
      auto gapPositive = builder.addBefore(ref, ir::Op::FGt(
        ir::ScalarType::eBool, gap, builder.makeConstant(0.0f)));
      back = builder.addBefore(ref, ir::Op::BAnd(
        ir::ScalarType::eBool, back, gapPositive));
      gap = builder.addBefore(ref, ir::Op::Select(
        ir::ScalarType::eF32, back, gap, builder.makeConstant(0.0f)));
      shifted = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sepEye, gap, shifted));

      builder.addBefore(ref, ir::Op::OutputStore(
        position, builder.makeConstant(0u), shifted));

      auto y = builder.addBefore(ref, ir::Op::OutputLoad(
        ir::ScalarType::eF32, position, builder.makeConstant(1u)));
      auto shiftedY = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sepY, depth, y));
      shiftedY = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sepYEye, rest, shiftedY));
      shiftedY = builder.addBefore(ref, ir::Op::FMad(
        ir::ScalarType::eF32, sepYEye, gap, shiftedY));

      builder.addBefore(ref, ir::Op::OutputStore(
        position, builder.makeConstant(1u), shiftedY));
    }

    static void rewriteBuiltIn(dxbc_spv::ir::Builder& builder, dxbc_spv::ir::SsaDef oldDef, dxbc_spv::ir::SsaDef newDef) {
      using namespace dxbc_spv;

      small_vector<ir::SsaDef, 32u> uses;
      builder.getUses(oldDef, uses);

      const auto& newOp = builder.getOp(newDef);

      for (auto use : uses) {
        const auto& useOp = builder.getOp(use);

        if (useOp.getOpCode() == ir::OpCode::eInputLoad) {
          if (newOp.getOpCode() == ir::OpCode::eDclPushData) {
            auto loadType = useOp.getType().getBaseType(0u);
            builder.rewriteOp(use, ir::Op::PushDataLoad(loadType, newDef, ir::SsaDef()));
          } else {
            builder.rewriteDef(use, newDef);
          }
        }
      }
    }

    static std::pair<dxbc_spv::ir::SsaDef, dxbc_spv::ir::ShaderStage> findEntryPoint(dxbc_spv::ir::Builder& builder) {
      using namespace dxbc_spv;

      auto [a, b] = builder.getDeclarations();

      for (auto iter = a; iter != b; iter++) {
        if (iter->getOpCode() == ir::OpCode::eEntryPoint)
          return std::make_pair(iter->getDef(), ir::ShaderStage(iter->getOperand(iter->getFirstLiteralOperandIndex())));
      }

      return {};
    }

  };


  
  D3D11CommonShader:: D3D11CommonShader() { }
  D3D11CommonShader::~D3D11CommonShader() { }
  
  
  D3D11CommonShader::D3D11CommonShader(
          D3D11Device*            pDevice,
          D3D11ClassLinkage*      pLinkage,
    const DxvkShaderHash&         ShaderKey,
    const DxvkIrShaderCreateInfo& ModuleInfo,
    const void*                   pShaderBytecode,
          size_t                  BytecodeLength,
    const D3D11ShaderIcbInfo&     Icb,
    const D3D11BindingMask&       BindingMask)
  : m_bindings(BindingMask) {
    if (Logger::logLevel() <= LogLevel::Debug)
      Logger::debug(str::format("Compiling shader ", ShaderKey.toString()));

    if (pLinkage)
      GatherInterefaceInfo(pLinkage, pShaderBytecode, BytecodeLength);

    CreateIrShader(pDevice, ShaderKey, ModuleInfo, pShaderBytecode, BytecodeLength, Icb);
    pDevice->GetDXVKDevice()->registerShader(m_shader);
  }


  void D3D11CommonShader::CreateIrShader(
          D3D11Device*            pDevice,
    const DxvkShaderHash&         ShaderKey,
    const DxvkIrShaderCreateInfo& ModuleInfo,
    const void*                   pShaderBytecode,
          size_t                  BytecodeLength,
    const D3D11ShaderIcbInfo&     Icb) {
    constexpr size_t MaxEmbeddedIcbSize = 64u;

    // Create icb if lowering is required
    size_t icbSizeInBytes = Icb.size * sizeof(*Icb.data);

    if (ModuleInfo.options.flags.test(DxvkShaderCompileFlag::LowerConstantArrays) && icbSizeInBytes > MaxEmbeddedIcbSize) {
      DxvkBufferCreateInfo info = { };
      info.size   = align(icbSizeInBytes, 256u);
      info.usage  = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
                  | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                  | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_2_TRANSFER_BIT
                  | util::pipelineStages(ShaderKey.stage());
      info.access = VK_ACCESS_UNIFORM_READ_BIT
                  | VK_ACCESS_TRANSFER_READ_BIT
                  | VK_ACCESS_TRANSFER_WRITE_BIT;
      info.debugName = "Icb";

      m_buffer = pDevice->GetDXVKDevice()->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

      pDevice->InitShaderIcb(this, icbSizeInBytes, Icb.data);
    }

    // Create actual shader converter
    m_shader = pDevice->GetDXVKDevice()->createCachedShader(
      ShaderKey.toString(), ModuleInfo, nullptr);

    if (!m_shader) {
      Rc<D3D11ShaderConverter> converter = new D3D11ShaderConverter(ShaderKey,
        ModuleInfo, pShaderBytecode, BytecodeLength, bool(m_buffer));

      m_shader = pDevice->GetDXVKDevice()->createCachedShader(
        ShaderKey.toString(), ModuleInfo, std::move(converter));
    }
  }


  void D3D11CommonShader::GatherInterefaceInfo(
          D3D11ClassLinkage*      pLinkage,
    const void*                   pShaderBytecode,
          size_t                  BytecodeLength) {
    dxbc_spv::dxbc::Container container(pShaderBytecode, BytecodeLength);
    dxbc_spv::util::ByteReader ifaceChunk(container.getInterfaceChunk());

    if (!ifaceChunk)
      return;

    dxbc_spv::dxbc::InterfaceChunk ifaceInfo(ifaceChunk);

    if (!ifaceInfo)
      return;

    auto typeInfos = ifaceInfo.getClassTypes();
    auto slotInfos = ifaceInfo.getInterfaceSlots();

    for (auto i = typeInfos.first; i != typeInfos.second; i++) {
      m_interfaces.AddType(i->id, i->name.c_str());
      pLinkage->AddType(i->name.c_str(), i->cbSize, i->srvCount, i->samplerCount);
    }

    for (auto i = slotInfos.first; i != slotInfos.second; i++) {
      for (const auto& e : i->entries)
        m_interfaces.AddSlotInfo(i->index, i->count, e.typeId, e.tableId);
    }

    auto instances = ifaceInfo.getClassInstances();

    for (auto i = instances.first; i != instances.second; i++) {
      D3D11_CLASS_INSTANCE_DESC desc = { };
      desc.ConstantBuffer = i->cbvIndex;
      desc.BaseConstantBufferOffset = i->cbvOffset;
      desc.BaseTexture = i->srvIndex & 0x7fu;
      desc.BaseSampler = i->samplerIndex & 0xfu;

      auto typeName = m_interfaces.GetTypeName(i->typeId);

      if (typeName)
        pLinkage->AddInstance(&desc, typeName, i->name.c_str());
    }
  }

  
  D3D11ShaderModuleSet:: D3D11ShaderModuleSet() { }
  D3D11ShaderModuleSet::~D3D11ShaderModuleSet() { }
  
  
  HRESULT D3D11ShaderModuleSet::GetShaderModule(
          D3D11Device*            pDevice,
          D3D11ClassLinkage*      pLinkage,
    const DxvkShaderHash&         ShaderKey,
    const DxvkIrShaderCreateInfo& ModuleInfo,
    const void*                   pShaderBytecode,
          size_t                  BytecodeLength,
    const D3D11ShaderIcbInfo&     Icb,
    const D3D11BindingMask&       BindingMask,
          D3D11CommonShader*      pShader) {
    std::unique_lock<dxvk::mutex> lock(m_mutex);

    auto entry = m_modules.find(ShaderKey);
    if (entry != m_modules.end()) {
      *pShader = entry->second;
      return S_OK;
    }

    D3D11CommonShader module;

    try {
      module = D3D11CommonShader(pDevice, pLinkage, ShaderKey,
        ModuleInfo, pShaderBytecode, BytecodeLength, Icb, BindingMask);
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      return E_INVALIDARG;
    }

    m_modules.insert({ ShaderKey, module });
    *pShader = std::move(module);
    return S_OK;
  }

}
