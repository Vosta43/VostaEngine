#include "vepch.h"
#include "PipelineConfig.h"

#include "Core/Json.h"
#include "Core/Log.h"

#include <algorithm>
#include <cctype>

namespace ve {

	namespace {

		std::string lower(const std::string& s) {
			std::string r = s;
			std::transform(r.begin(), r.end(), r.begin(),
				[](unsigned char c) { return (char)std::tolower(c); });
			return r;
		}

		TextureInternalFormat parseInternalFormat(const std::string& s) {
			if (s.empty()) return TextureInternalFormat::RGBA8;
			if (s == "RGBA8")    return TextureInternalFormat::RGBA8;
			if (s == "RGBA16F")  return TextureInternalFormat::RGBA16F;
			if (s == "R32I")     return TextureInternalFormat::R32I;
			if (s == "R16UI")    return TextureInternalFormat::R16UI;
			if (s == "R32F")     return TextureInternalFormat::R32F;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown internalFormat '%s', using RGBA8", s.c_str());
			return TextureInternalFormat::RGBA8;
		}

		TextureDataFormat defaultFormat(TextureInternalFormat f) {
			if (f == TextureInternalFormat::R32I || f == TextureInternalFormat::R16UI)
				return TextureDataFormat::RED_INTEGER;
			if (f == TextureInternalFormat::R32F)
				return TextureDataFormat::RED;
			return TextureDataFormat::RGBA;
		}

		TextureDataType defaultType(TextureInternalFormat f) {
			switch (f) {
				case TextureInternalFormat::RGBA16F: return TextureDataType::FLOAT;
				case TextureInternalFormat::R32I:    return TextureDataType::INT;
				case TextureInternalFormat::R16UI:   return TextureDataType::UNSIGNED_SHORT;
				case TextureInternalFormat::R32F:    return TextureDataType::FLOAT;
				default:                             return TextureDataType::UNSIGNED_BYTE;
			}
		}

		TextureDataFormat parseDataFormat(const std::string& s, TextureInternalFormat f) {
			if (s.empty()) return defaultFormat(f);
			if (s == "RGBA")        return TextureDataFormat::RGBA;
			if (s == "RED_INTEGER") return TextureDataFormat::RED_INTEGER;
			if (s == "RED")         return TextureDataFormat::RED;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown format '%s', deriving from internalFormat", s.c_str());
			return defaultFormat(f);
		}

		TextureDataType parseDataType(const std::string& s, TextureInternalFormat f) {
			if (s.empty()) return defaultType(f);
			if (s == "UNSIGNED_BYTE")  return TextureDataType::UNSIGNED_BYTE;
			if (s == "FLOAT")          return TextureDataType::FLOAT;
			if (s == "INT")            return TextureDataType::INT;
			if (s == "UNSIGNED_SHORT") return TextureDataType::UNSIGNED_SHORT;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown type '%s', deriving from internalFormat", s.c_str());
			return defaultType(f);
		}

		TextureFilter parseFilter(const std::string& s) {
			if (s.empty()) return TextureFilter::LINEAR;
			const std::string l = lower(s);
			if (l == "linear")  return TextureFilter::LINEAR;
			if (l == "nearest") return TextureFilter::NEAREST;
			if (l == "nearest_mipmap_nearest") return TextureFilter::NEAREST_MIPMAP_NEAREST;
			if (l == "linear_mipmap_nearest")  return TextureFilter::LINEAR_MIPMAP_NEAREST;
			if (l == "nearest_mipmap_linear")  return TextureFilter::NEAREST_MIPMAP_LINEAR;
			if (l == "linear_mipmap_linear")   return TextureFilter::LINEAR_MIPMAP_LINEAR;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown filter '%s', using linear", s.c_str());
			return TextureFilter::LINEAR;
		}

		BlendFactor parseBlend(const std::string& s, BlendFactor def) {
			if (s.empty()) return def;
			const std::string l = lower(s);
			if (l == "zero")                 return BlendFactor::Zero;
			if (l == "one")                  return BlendFactor::One;
			if (l == "src_alpha")            return BlendFactor::SrcAlpha;
			if (l == "one_minus_src_alpha")  return BlendFactor::OneMinusSrcAlpha;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown blend factor '%s', using default", s.c_str());
			return def;
		}

		CompareOp parseDepthFunc(const std::string& s) {
			const std::string l = lower(s);
			if (l.empty())  return CompareOp::Greater;
			if (l == "gequal")  return CompareOp::GEqual;
			if (l == "greater") return CompareOp::Greater;
			VE_CORE_WARN_PRINT("PipelineConfig: depthFunc '%s' unsupported, using greater", s.c_str());
			return CompareOp::Greater;
		}

		UniformKind parseUniformKind(const std::string& s) {
			const std::string l = lower(s);
			if (l.empty()) return UniformKind::Float;
			if (l == "float") return UniformKind::Float;
			if (l == "int")   return UniformKind::Int;
			if (l == "bool")  return UniformKind::Bool;
			if (l == "vec2")  return UniformKind::Vec2;
			if (l == "vec3")  return UniformKind::Vec3;
			if (l == "vec4")  return UniformKind::Vec4;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown uniform kind '%s', using float", s.c_str());
			return UniformKind::Float;
		}

		SettingsApply parseApply(const std::string& s) {
			const std::string l = lower(s);
			if (l.empty() || l == "uniform") return SettingsApply::Uniform;
			if (l == "resource") return SettingsApply::Resource;
			if (l == "pass")     return SettingsApply::Pass;
			if (l == "variant")  return SettingsApply::Variant;
			VE_CORE_WARN_PRINT("PipelineConfig: unknown settings apply '%s', using uniform", s.c_str());
			return SettingsApply::Uniform;
		}

		FboAttachmentDef parseAttachment(const JsonReader& el) {
			FboAttachmentDef a;
			a.slot = el.getInt("slot", 0);
			a.internalFormat = parseInternalFormat(el.getString("internalFormat"));
			a.format = parseDataFormat(el.getString("format"), a.internalFormat);
			a.type = parseDataType(el.getString("type"), a.internalFormat);
			a.minFilter = parseFilter(el.getString("minFilter"));
			a.magFilter = parseFilter(el.getString("magFilter"));
			return a;
		}

		FboDef parseFbo(const JsonReader& el) {
			FboDef f;
			f.name = el.getString("name");
			f.widthScale = el.getFloat("widthScale", 1.0f);
			f.heightScale = el.getFloat("heightScale", 1.0f);
			f.width = (uint32_t)std::max(0, el.getInt("width", 0));
			f.height = (uint32_t)std::max(0, el.getInt("height", 0));
			f.hasDepth = el.getBool("depth", false);
			f.depthCompare = el.getBool("depthCompare", false);

			const size_t n = el.arraySize("attachments");
			f.attachments.reserve(n);
			for (size_t i = 0; i < n; ++i)
				f.attachments.push_back(parseAttachment(el.at("attachments", i)));
			return f;
		}

		PassInputDef parseInput(const JsonReader& el) {
			PassInputDef in;
			in.uniform = el.getString("uniform");
			in.unit = el.getInt("unit", 0);
			in.source = el.getString("source");
			in.type = el.getString("type");
			in.attachment = el.getInt("attachment", 0);
			in.depth = el.getBool("depth", false);
			return in;
		}

		PassStateDef parseState(const JsonReader& el) {
			PassStateDef s;
			if (el.has("blend"))      s.blend = el.getBool("blend", false);
			if (el.has("src"))        s.src = parseBlend(el.getString("src"), BlendFactor::SrcAlpha);
			if (el.has("dst"))        s.dst = parseBlend(el.getString("dst"), BlendFactor::OneMinusSrcAlpha);
			if (el.has("depthTest"))  s.depthTest = el.getBool("depthTest", false);
			if (el.has("depthWrite")) s.depthWrite = el.getBool("depthWrite", false);
			if (el.has("depthFunc"))  s.depthFunc = parseDepthFunc(el.getString("depthFunc"));

			// Subkeys Vosta's RenderCommand has no way to express. Parse-and-ignore.
			const char* unsupported[] = { "cull", "polygon_offset", "line_width", "topology", "colorWrite" };
			for (const char* k : unsupported)
				if (el.has(k))
					VE_CORE_WARN_PRINT("PipelineConfig: pass state '%s' is unsupported in Vosta, ignored", k);
			return s;
		}

		PassDef parsePass(const JsonReader& el) {
			PassDef p;
			p.name = el.getString("name");
			p.type = el.getString("type");
			p.target = el.getString("target");
			p.shader = el.getString("shader");
			p.index = el.getInt("index", -1);
			p.depthFrom = el.getString("depthFrom");

			const size_t nIn = el.arraySize("inputs");
			p.inputs.reserve(nIn);
			for (size_t i = 0; i < nIn; ++i)
				p.inputs.push_back(parseInput(el.at("inputs", i)));

			if (el.has("clear")) {
				const JsonReader c = el.child("clear");
				p.clear.enabled = true;
				p.clear.color[0] = c.getFloat("r", 0.0f);
				p.clear.color[1] = c.getFloat("g", 0.0f);
				p.clear.color[2] = c.getFloat("b", 0.0f);
				p.clear.color[3] = c.getFloat("a", 1.0f);
				p.clear.depth = c.getBool("depth", false);
			}

			if (el.has("state")) {
				p.state = parseState(el.child("state"));
				p.hasState = true;
			}

			if (el.has("viewport")) {
				const JsonReader v = el.child("viewport");
				const std::string mode = lower(v.getString("mode"));
				p.hasViewport = true;
				if (mode == "frame") {
					p.viewport.mode = PassViewport::Mode::Frame;
				}
				else if (mode == "explicit") {
					p.viewport.mode = PassViewport::Mode::Explicit;
					p.viewport.x = v.getInt("x", 0);
					p.viewport.y = v.getInt("y", 0);
					p.viewport.width = (uint32_t)std::max(0, v.getInt("width", 0));
					p.viewport.height = (uint32_t)std::max(0, v.getInt("height", 0));
				}
				else {
					p.viewport.mode = PassViewport::Mode::Target;
				}
			}

			if (el.has("when")) {
				const JsonReader w = el.child("when");
				p.when.provider = w.getString("from");
				p.when.negate = w.getBool("not", false);
				p.hasCondition = true;
			}

			const size_t nHist = el.arraySize("history");
			for (size_t i = 0; i < nHist; ++i)
				p.history.push_back(el.at("history", i).asString());

			if (el.has("draw")) {
				const JsonReader d = el.child("draw");
				p.hasDraw = true;
				p.draw.layerMask = (uint32_t)d.getInt("layerMask", -1);
				p.draw.materialShader = d.getBool("materialShader", true);
				p.draw.rvt = d.getBool("rvt", true);
				const size_t nD = d.arraySize("uniforms");
				for (size_t i = 0; i < nD; ++i) {
					const JsonReader u = d.at("uniforms", i);
					PerDrawUniformDef du;
					du.uniform = u.getString("uniform");
					du.source = u.getString("source");
					p.draw.uniforms.push_back(du);
				}
			}

			const size_t nU = el.arraySize("uniforms");
			for (size_t i = 0; i < nU; ++i) {
				const JsonReader u = el.at("uniforms", i);
				UniformValueDef uv;
				uv.uniform = u.getString("uniform");
				uv.kind = parseUniformKind(u.getString("kind"));
				uv.v[0] = u.getFloat("x", 0.0f);
				uv.v[1] = u.getFloat("y", 0.0f);
				uv.v[2] = u.getFloat("z", 0.0f);
				uv.v[3] = u.getFloat("w", 0.0f);
				p.uniforms.push_back(uv);
			}
			return p;
		}

		SettingDef parseSetting(const JsonReader& el) {
			SettingDef s;
			s.name = el.getString("name");
			s.apply = parseApply(el.getString("apply"));
			s.uniform = el.getString("uniform");
			s.target = el.getString("target");
			s.kind = parseUniformKind(el.getString("kind"));
			s.value[0] = el.getFloat("value", 0.0f);
			s.boolValue = el.getBool("value", false);
			s.minValue = el.getFloat("min", 0.0f);
			s.maxValue = el.getFloat("max", 1.0f);

			const size_t n = el.arraySize("values");
			for (size_t i = 0; i < n; ++i)
				s.discrete.push_back(el.at("values", i).asFloat());

			if (s.apply == SettingsApply::Variant)
				VE_CORE_WARN_PRINT("PipelineConfig: setting '%s' is a variant; not implemented in Vosta", s.name.c_str());
			return s;
		}

	} // namespace

	bool PipelineConfig::load(const std::string& absPath) {
		JsonReader root;
		if (!JsonReader::load(absPath, root) || !root.valid()) {
			VE_CORE_WARN_PRINT("PipelineConfig: failed to load '%s'", absPath.c_str());
			return false;
		}

		shaders.clear();
		framebuffers.clear();
		passes.clear();
		settings.clear();

		const size_t nS = root.arraySize("shaders");
		for (size_t i = 0; i < nS; ++i) {
			const JsonReader el = root.at("shaders", i);
			ShaderDef s;
			s.name = el.getString("name");
			s.path = el.getString("path");
			shaders.push_back(std::move(s));
		}

		const size_t nF = root.arraySize("framebuffers");
		for (size_t i = 0; i < nF; ++i)
			framebuffers.push_back(parseFbo(root.at("framebuffers", i)));

		const size_t nP = root.arraySize("passes");
		for (size_t i = 0; i < nP; ++i)
			passes.push_back(parsePass(root.at("passes", i)));

		const size_t nSet = root.arraySize("settings");
		for (size_t i = 0; i < nSet; ++i)
			settings.push_back(parseSetting(root.at("settings", i)));

		if (passes.empty()) {
			VE_CORE_WARN_PRINT("PipelineConfig: '%s' declares no passes", absPath.c_str());
			return false;
		}
		return true;
	}

	PipelineConfig PipelineConfig::makeDefault() {
		PipelineConfig c;

		c.shaders = {
			{ "gbuffer",           "VostaEngine/resources/shaders/gbuffer.glsl" },
			{ "volume_cloud_pass", "VostaEngine/resources/shaders/volume_cloud_pass.glsl" },
			{ "cloud_taa",         "VostaEngine/resources/shaders/cloud_taa.glsl" },
			{ "volumetric_light",  "VostaEngine/resources/shaders/volumetric_light.glsl" },
			{ "pbrlighting",       "VostaEngine/resources/shaders/pbrlighting.glsl" },
			{ "taa",               "VostaEngine/resources/shaders/taa.glsl" },
			{ "postprocess",       "VostaEngine/resources/shaders/postprocess.glsl" },
			{ "screen",            "VostaEngine/resources/shaders/screen.glsl" },
			{ "rvt_debug",         "VostaEngine/resources/shaders/rvt_debug.glsl" },
			{ "debug_lines",       "VostaEngine/resources/shaders/debug_lines.glsl" },
		};

		auto color = [](int slot, TextureInternalFormat fmt) {
			FboAttachmentDef a;
			a.slot = slot;
			a.internalFormat = fmt;
			a.format = defaultFormat(fmt);
			a.type = defaultType(fmt);
			return a;
		};

		auto fbo = [](const char* name, float wScale, float hScale, bool depth,
		              std::vector<FboAttachmentDef> atts) {
			FboDef f;
			f.name = name;
			f.widthScale = wScale;
			f.heightScale = hScale;
			f.hasDepth = depth;
			f.attachments = std::move(atts);
			return f;
		};

		c.framebuffers = {
			fbo("gbuffer", 1.0f, 1.0f, true, {
				color(0, TextureInternalFormat::RGBA8),
				color(1, TextureInternalFormat::RGBA16F),
				color(2, TextureInternalFormat::RGBA8),
				color(3, TextureInternalFormat::RGBA16F),
			}),
			fbo("hdr", 1.0f, 1.0f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("cloud", 0.25f, 0.25f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("cloudTaaA", 0.25f, 0.25f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("cloudTaaB", 0.25f, 0.25f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("volumetricA", 0.5f, 0.5f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("volumetricB", 0.5f, 0.5f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("taaA", 1.0f, 1.0f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("taaB", 1.0f, 1.0f, false, { color(0, TextureInternalFormat::RGBA16F) }),
			fbo("post", 1.0f, 1.0f, false, { color(0, TextureInternalFormat::RGBA8) }),
		};

		auto pass = [](const char* name, const char* type, const char* target, const char* shader) {
			PassDef p;
			p.name = name;
			p.type = type;
			p.target = target;
			p.shader = shader;
			return p;
		};

		auto clearPass = [](PassDef& p, bool depth) {
			p.clear.enabled = true;
			p.clear.depth = depth;
		};

		auto frameViewport = [](PassDef& p) {
			p.hasViewport = true;
			p.viewport.mode = PassViewport::Mode::Frame;
		};

		// Fills the runtime virtual texture's pages. Declares no target: it binds
		// its own bake framebuffer, and no-ops when the frame has no RVT.
		PassDef rvtBake = pass("rvtBake", "rvtbake", "", "");

		auto opaqueState = [](PassDef& p) {
			p.hasState = true;
			p.state.blend = false;
			p.state.depthTest = true;
			p.state.depthWrite = true;
		};

		PassDef gbuffer = pass("gbuffer", "drawMeshes", "gbuffer", "gbuffer");
		frameViewport(gbuffer);
		clearPass(gbuffer, true);
		opaqueState(gbuffer);
		gbuffer.hasDraw = true;
		gbuffer.draw.layerMask = 1u;   // RenderLayer::Default
		gbuffer.draw.materialShader = true;
		gbuffer.draw.rvt = true;
		gbuffer.draw.uniforms = {
			{ "u_ViewProj",    "@camera.viewProj" },
			{ "u_Model",       "@mesh.model" },
			{ "u_Time",        "@time.total" },
			{ "u_WorldOrigin", "@world.origin" },
		};
		{
			UniformValueDef coordMode;
			coordMode.uniform = "u_CoordMode";
			coordMode.kind = UniformKind::Int;
			gbuffer.uniforms.push_back(coordMode);
		}

		// Cube-sphere tiles share the gbuffer target and are drawn after the meshes.
		PassDef globe = pass("globe", "drawGlobe", "gbuffer", "");
		opaqueState(globe);

		// cloud/cloudTaa run unconditionally: with no atmosphere they clear the
		// cloud buffer to transparent and consumers composite nothing, matching
		// the pre-data-driven behaviour. (A `when` gate would skip them and leave
		// stale cloud textures bound on the units consumers sample.)
		PassDef cloud = pass("cloud", "cloud", "cloud", "volume_cloud_pass");
		clearPass(cloud, false);

		PassDef cloudTaa = pass("cloudTaa", "cloudtaa", "cloudTaaA", "cloud_taa");
		cloudTaa.history = { "cloudTaaA", "cloudTaaB" };
		clearPass(cloudTaa, false);
		cloudTaa.inputs = {
			{ "u_CloudColor", 0, "cloud", "2d", 0, false },
			{ "u_History",    1, "@history", "2d", 0, false },
		};

		// God-rays: half-res, shadow-mapped ray march with temporal accumulation.
		// Runs unconditionally (no `when`): the HDR pass samples its output, and a
		// gate would leave a stale texture bound on that unit — the same reason the
		// cloud passes run unconditionally. It clears to black when inactive.
		PassDef volumetric = pass("volumetric", "volumetric", "volumetricA", "volumetric_light");
		volumetric.history = { "volumetricA", "volumetricB" };
		clearPass(volumetric, false);
		volumetric.inputs = {
			{ "u_DepthMap",   0,  "gbuffer", "2d", 0, true  },
			{ "u_History",    1,  "@history","2d", 0, false },
			{ "u_ShadowMap0", 13, "shadow0", "2d", 0, true  },
			{ "u_ShadowMap1", 14, "shadow1", "2d", 0, true  },
			{ "u_ShadowMap2", 15, "shadow2", "2d", 0, true  },
		};
		{
			UniformValueDef shadowSamples;
			shadowSamples.uniform = "SHADOW_SAMPLES";
			shadowSamples.kind = UniformKind::Float;
			shadowSamples.v[0] = 9.0f;
			volumetric.uniforms.push_back(shadowSamples);
		}

		PassDef hdr = pass("hdr", "hdr", "hdr", "pbrlighting");
		frameViewport(hdr);
		clearPass(hdr, false);
		hdr.inputs = {
			{ "u_AlbedoMap",        0, "gbuffer",  "2d", 0, false },
			{ "u_NormalMap",        1, "gbuffer",  "2d", 1, false },
			{ "u_MaterialMap",      2, "gbuffer",  "2d", 2, false },
			{ "u_EmissiveMap",      16, "gbuffer",  "2d", 3, false },
			{ "u_DepthMap",         3, "gbuffer",  "2d", 0, true  },
			{ "u_CloudTex",         4, "cloudTaa", "2d", 0, false },
			{ "u_SkyboxMap",        5, "@skybox",       "cube", 0, false },
			{ "u_IrradianceMap",    6, "@irradiance",   "cube", 0, false },
			{ "u_PrefilteredEnvMap",7, "@prefilteredEnv","cube", 0, false },
			{ "u_BRDFLUT",          8, "@brdfLUT",      "2d",   0, false },
			// The volumetric pass always runs and writes its half-res buffer, so
			// this resolves to a defined texture (black when no god-rays).
			{ "u_VolumetricTex",    17, "volumetric", "2d", 0, false },
		};

		PassDef taa = pass("taa", "taa", "taaA", "taa");
		taa.history = { "taaA", "taaB" };
		clearPass(taa, false);
		taa.inputs = {
			{ "u_HDRColor", 0, "@previous", "2d", 0, false },
			{ "u_DepthMap", 1, "gbuffer",   "2d", 0, true  },
			{ "u_History",  2, "@history",  "2d", 0, false },
			{ "u_CloudTex", 3, "cloudTaa",  "2d", 0, false },
		};
		// Gated on the "taa" provider. Safe to skip: post reads "@previous" (a
		// moving ref), so it falls through to the HDR buffer instead of sampling a
		// stale taaA by name.
		taa.when.provider = "taa";
		taa.hasCondition = true;

		PassDef post = pass("post", "post", "post", "postprocess");
		frameViewport(post);
		clearPass(post, false);
		post.inputs = {
			{ "u_HDRColor", 0, "@previous", "2d", 0, false },
		};

		PassDef present = pass("present", "present", "@default", "screen");
		present.inputs = {
			{ "u_ScreenTexture", 0, "@previous", "2d", 0, false },
			{ "u_DepthMap",      1, "gbuffer",   "2d", 0, true  },
		};

		// Component-driven game content, composited into the presented image.
		// Skybox and sprites inherit the presented state, as the host overlay did.
		PassDef skybox = pass("skybox", "drawSkybox", "@output", "");
		skybox.when.provider = "hasSkybox";
		skybox.hasCondition = true;
		frameViewport(skybox);

		PassDef sprites = pass("sprites", "drawSprites", "@output", "");
		frameViewport(sprites);
		sprites.hasDraw = true;
		sprites.draw.layerMask = 2u;   // RenderLayer::Transparent

		PassDef particles = pass("particles", "drawParticles", "@output", "");
		frameViewport(particles);
		particles.hasState = true;
		particles.state.blend = true;
		particles.state.src = BlendFactor::SrcAlpha;
		particles.state.dst = BlendFactor::OneMinusSrcAlpha;
		particles.state.depthTest = false;
		particles.hasDraw = true;
		particles.draw.layerMask = 2u;   // RenderLayer::Transparent

		// Soft-body wireframe: an overlay over the presented image with depth test
		// off, so it needs no gbuffer depth. Gated on a body requesting it.
		PassDef softBodyDebug = pass("softBodyDebug", "debugLines", "@output", "debug_lines");
		softBodyDebug.when.provider = "softBodyDebug";
		softBodyDebug.hasCondition = true;
		frameViewport(softBodyDebug);
		softBodyDebug.hasState = true;
		softBodyDebug.state.blend = false;
		softBodyDebug.state.depthTest = false;
		softBodyDebug.state.depthWrite = false;

		// Bake inspector: overwrites the presented image while the RVT debug view
		// is on. Gated, so it costs nothing otherwise. Stays last so it covers the
		// overlays above.
		PassDef rvtDebug = pass("rvtDebug", "rvtdbg", "@default", "rvt_debug");
		rvtDebug.when.provider = "rvtDebug";
		rvtDebug.hasCondition = true;

		c.passes = { rvtBake, gbuffer, globe, cloud, cloudTaa, volumetric, hdr, taa,
		             post, present, skybox, sprites, particles, softBodyDebug, rvtDebug };
		return c;
	}

}
