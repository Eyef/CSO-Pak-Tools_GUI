#include "ModelViewWidget.h"

#include <QMatrix4x4>
#include <QMouseEvent>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QTimer>
#include <QWheelEvent>
#include <QtMath>
#include <QVector2D>
#include <QVector3D>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

// GL_MAX (blend equation) is GL 1.4 and not exposed by every platform's
// base GL header (Windows' gl.h is 1.1).
#ifndef GL_MAX
#define GL_MAX 0x8008
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP 0x8513
#endif
#ifndef GL_TEXTURE_CUBE_MAP_POSITIVE_X
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

namespace cso_gui
{
	namespace
	{
		// Near-plane distance used for the first-person projection in
		// SetupMatrices, duplicated here so ComputeBounds can skip vertices
		// that would be clipped anyway when estimating the required FOV.
		constexpr float kFirstPersonNear = 1.0f;

		constexpr const char *kVertexShader = R"(
#version 330 core
in vec3 aPosition;
in vec3 aNormal;
in vec2 aTexCoord;
uniform mat4 uMvp;
uniform mat4 uNormalMatrix;
uniform mat4 uViewModel;
uniform float uUseTex;
out vec3 vNormal;
out vec2 vTexCoord;
out vec3 vEyePos;
void main()
{
	gl_Position = uMvp * vec4(aPosition, 1.0);
	vNormal = mat3(uNormalMatrix) * aNormal;
	vTexCoord = aTexCoord;
	vEyePos = (uViewModel * vec4(aPosition, 1.0)).xyz;
}
)";

		constexpr const char *kFragmentShader = R"(
#version 330 core
in vec3 vNormal;
in vec2 vTexCoord;
in vec3 vEyePos;
uniform sampler2D uTexture;
uniform samplerCube uEnvCube;
uniform mat4 uEnvMatrix;
uniform float uUseTex;
uniform float uUseEnv;
uniform float uEnvAddBright;
uniform vec3 uLightDir;
uniform vec3 uFillLightDir;
uniform vec4 uColor;
uniform float uUnlit;
uniform float uChrome;
uniform vec2 uUvOffset;  // flowing textures
// 0 = normal on-screen output (alpha = texture alpha);
// 1 = transparent-screenshot opaque pass (alpha forced to 1);
// 2 = transparent-screenshot additive pass: premultiplied light, with alpha
//     = its brightest channel (blended with GL_MAX on alpha).
uniform float uAlphaMode;
// 1 = classic 0.5 alpha cutoff (cut-outs, opaque, additive); 0 = keep soft
// alpha so a "$...a" weapon paint can alpha-blend with its TGA alpha.
uniform float uAlphaTest;
out vec4 FragColor;
void main()
{
	vec3 n = normalize(vNormal);
	float diffMain = max(dot(n, normalize(uLightDir)), 0.0);
	float diffFill = max(dot(n, normalize(uFillLightDir)), 0.0);
	// The fill term is purely additive on top of the original single-light
	// formula (0.35 + 0.65*diffMain) rather than splitting its weight with
	// the key light, so a surface the key light already lit well is at
	// least as bright as before -- only surfaces the key light misses (and
	// the fill catches instead) get brighter than the old flat 0.35 floor.
	float light = min(0.35 + 0.65 * diffMain + 0.35 * diffFill, 1.0);
	vec4 base = vec4(uColor.rgb, 1.0);
	if (uUseTex > 0.5)
		base = texture(uTexture, uChrome > 0.5 ? n.xy * 0.5 + 0.5 : vTexCoord + uUvOffset);
	if (uAlphaTest > 0.5 && base.a < 0.5)
		discard;
	// Additive/glow textures (STUDIO_NF_ADDITIVE, e.g. fire, eye glow,
	// particle FX) represent self-illumination, not a lit surface -- draw
	// them at their own texture brightness instead of modulating by scene
	// lighting, which would incorrectly dim or tint them.
	vec3 shaded = mix(base.rgb * light, base.rgb, uUnlit);
	// CSO environment map ("$20@NNN" / "@NNN" textures): the reflection
	// vector is computed in eye space (camera at the origin), rotated back
	// to model axes with Z negated, and multiplies the shaded diffuse.
	if (uUseEnv > 0.5)
	{
		vec3 refl = reflect(normalize(vEyePos), n);
		vec3 envDir = (uEnvMatrix * vec4(refl, 0.0)).xyz;
		shaded = (shaded + vec3(uEnvAddBright)) * texture(uEnvCube, envDir).rgb;
	}
	if (uAlphaMode > 1.5)
	{
		vec3 glow = shaded * base.a;
		FragColor = vec4(glow, max(glow.r, max(glow.g, glow.b)));
	}
	else if (uAlphaMode > 0.5)
		FragColor = vec4(shaded, 1.0);
	else
		FragColor = vec4(shaded, base.a);
}
)";
	}

	namespace
	{
		constexpr const char *kSpriteVertexShader = R"(
#version 330 core
in vec3 aPosition;
in vec2 aTexCoord;
uniform mat4 uMvp;
out vec2 vTexCoord;
void main()
{
	gl_Position = uMvp * vec4(aPosition, 1.0);
	vTexCoord = aTexCoord;
}
)";

		constexpr const char *kSpriteFragmentShader = R"(
#version 330 core
in vec2 vTexCoord;
uniform sampler2D uTexture;
uniform float uAmount;
uniform float uIgnoreAlpha;
uniform float uGlowCapture; // transparent screenshot, additive sprite
out vec4 FragColor;
void main()
{
	vec4 c = texture(uTexture, vTexCoord);
	if (uIgnoreAlpha > 0.5)
		c.a = 1.0;
	c.a *= uAmount;
	if (uGlowCapture > 0.5)
	{
		vec3 glow = c.rgb * c.a;
		FragColor = vec4(glow, max(glow.r, max(glow.g, glow.b)));
	}
	else
		FragColor = c;
}
)";

		// The black-background effect textures, see AdditiveSourceFor.
		ModelViewWidget::AdditiveSource AdditiveFromTexture(const StudioModel::Texture &tex)
		{
			using Source = ModelViewWidget::AdditiveSource;
			// A weapon paint whose file name has a "$" state replaces the whole
			// model-texture name state (CStudioModelRenderer::ResolveMeshMaterialState).
			if (tex.paintHasNameState)
			{
				if (tex.paintBlend == StudioModel::TextureBlendMode::Additive ||
					tex.paintBlend == StudioModel::TextureBlendMode::AdditiveAlpha)
					return Source::PaintState;
				return Source::None;
			}
			if ((tex.flags & 0x20) != 0)
				return Source::Flag;

			// Empirically observed CSO naming convention (confirmed across ~20
			// models by hand): textures named with these prefixes are
			// consistently black-background effect textures, even when the
			// file's own STUDIO_NF_ADDITIVE flag isn't set.
			const QString name = QString::fromStdString(tex.name);
			if (name.startsWith(QStringLiteral("$0a"), Qt::CaseInsensitive) ||
				name.startsWith(QStringLiteral("$0b"), Qt::CaseInsensitive) ||
				// "ef_" = effect textures (e.g. ef_sewerhole*.bmp): black is
				// transparent, no flag set in the file.
				name.startsWith(QStringLiteral("ef_"), Qt::CaseInsensitive))
				return Source::NamePrefix;

			return Source::None;
		}

		std::unique_ptr<QOpenGLTexture> UploadTexture(const QImage &image)
		{
			auto glTex = std::make_unique<QOpenGLTexture>(image);
			glTex->setMinificationFilter(QOpenGLTexture::Linear);
			glTex->setMagnificationFilter(QOpenGLTexture::Linear);
			glTex->setWrapMode(QOpenGLTexture::ClampToEdge);
			return glTex;
		}

		// Texture index a mesh uses in a skin family, -1 if there is none.
		int SkinTexture(const StudioModel &model, int family, int skinref)
		{
			const int families = model.SkinFamilyCount();
			const auto &refs = model.SkinRefs();
			const int perFamily = refs.empty() ? 0
				: static_cast<int>(refs.size()) / std::max(families, 1);
			if (families <= 0 || perFamily <= 0)
				return skinref;
			const int index = std::clamp(family, 0, families - 1) * perFamily + skinref;
			if (index < 0 || index >= static_cast<int>(refs.size()))
				return -1;
			const int ref = refs[static_cast<size_t>(index)];
			return ref >= 0 && ref < static_cast<int>(model.Textures().size()) ? ref : -1;
		}
	}

	struct EnvMapFallback
	{
		int id;
		const char *cubeName;
	};

	// Values of the retail shader/env.txt mapping (hw.dll). addBright is 0
	// in every retail @NNN material.
	constexpr EnvMapFallback kEnvMapFallbacks[] =
	{
		{ 0, "env0" }, { 1, "office" }, { 2, "cx2" }, { 3, "cx3" }, { 4, "wm" },
		{ 5, "blue" }, { 6, "trophy_" }, { 7, "red" }, { 8, "crom" },
	};

	const char *EnvCubeNameForToken(int token, float &addBright)
	{
		addBright = 0.0f;
		for (const auto &entry : kEnvMapFallbacks)
			if (entry.id == token)
				return entry.cubeName;
		return nullptr;
	}

	// Destination texel of source texel (row y, column x) for each face, in
	// face order rt, bk, lf, ft, up, dn (the engine's cube-face transform).
	int CubeFaceDestIndex(int face, int y, int x, int n)
	{
		switch (face)
		{
		case 1: return (n - 1 - y) * n + x;                    // bk: vertical flip
		case 2: return (n - 1 - x) * n + (n - 1 - y);          // lf: anti-transpose
		case 3: return y * n + (n - 1 - x);                    // ft: horizontal flip
		default: return x * n + y;                             // rt, up, dn: transpose
		}
	}

	QImage BuildEnvCubeFace(const QImage &source, int face, int n)
	{
		const QImage rgba = source.convertToFormat(QImage::Format_RGBA8888);
		QImage result(n, n, QImage::Format_RGBA8888);
		const int sw = rgba.width(), sh = rgba.height();
		for (int y = 0; y < n; ++y)
		{
			const uchar *srcRow = rgba.constScanLine(y * sh / n);
			for (int x = 0; x < n; ++x)
			{
				const uchar *src = srcRow + (x * sw / n) * 4;
				const int di = CubeFaceDestIndex(face, y, x, n);
				uchar *dst = result.scanLine(di / n) + (di % n) * 4;
				dst[0] = src[0];
				dst[1] = src[1];
				dst[2] = src[2];
				dst[3] = src[3];
			}
		}
		return result;
	}

	ModelViewWidget::ModelViewWidget(QWidget *parent)
		: QOpenGLWidget(parent)
	{
		setFocusPolicy(Qt::StrongFocus);
		boundSpriteClock_.start();
		boundSpriteTimer_ = new QTimer(this);
		boundSpriteTimer_->setInterval(33);
		connect(boundSpriteTimer_, &QTimer::timeout, this, &ModelViewWidget::OnBoundSpriteTick);
	}

	ModelViewWidget::~ModelViewWidget()
	{
		// QOpenGLWidget cleans up its context; our buffers are child objects.
		if (context() && isValid())
		{
			makeCurrent();
			effectTextures_.clear();
			parts_.clear();
			spriteVao_.destroy();
			spriteVbo_.destroy();
			for (auto &entry : envCubeTextures_)
			{
				if (entry.second != 0)
					glDeleteTextures(1, &entry.second);
			}
			doneCurrent();
		}
	}

	void ModelViewWidget::SetEnvImageLoader(std::function<QImage(const QString &)> loader)
	{
		envImageLoader_ = std::move(loader);
	}

	void ModelViewWidget::SetBoundSprites(std::vector<BoundSprite> sprites)
	{
		boundSprites_ = std::move(sprites);
		boundSpriteTexturesDirty_ = true;
		lastBoundSpriteFrames_.clear();
		// Rebuild on the next paint so BuildGpuMeshes (which owns the GL
		// context) uploads the sprite frames.
		gpuBuilt_ = false;
		UpdateBoundSpriteTimer();
		update();
	}

	void ModelViewWidget::SetTextureScrolls(std::vector<TextureScroll> scrolls)
	{
		textureScrolls_ = std::move(scrolls);
		gpuBuilt_ = false;
		UpdateBoundSpriteTimer();
		update();
	}

	bool ModelViewWidget::HasScrollingTexture() const
	{
		if (!textureScrolls_.empty() || !effects_.scrolls.empty())
			return true;
		return std::any_of(parts_.begin(), parts_.end(), [](const PartRuntime &runtime)
			{ return runtime.part.state >= 0 && !runtime.part.scrolls.empty(); });
	}

	void ModelViewWidget::SetReskinnedTextureIndices(std::vector<int> indices)
	{
		reskinnedTextureIndices_.clear();
		for (const int index : indices)
			reskinnedTextureIndices_.insert(index);
		if (!parts_.empty())
			gpuBuilt_ = false;  // parts share the main model's repainted textures
		UpdateBoundSpriteTimer();
		update();
	}

	int ModelViewWidget::ResolveBoundSpriteFrame(const BoundSprite &sprite, int sequence,
		float modelFrame, float currentTime) const
	{
		if (sprite.frames.empty())
			return -1;

		const BoundSpriteSequence *matched = nullptr;
		for (const auto &seq : sprite.sequences)
		{
			if (seq.index == sequence)
			{
				matched = &seq;
				break;
			}
		}
		if (matched == nullptr)
			return -1;

		// Without endFrame
		// the sprite's last frame index is used; non-looped synced frames
		// clamp to endFrame; time-driven frames cycle [startFrame, endFrame).
		const int numFrames = static_cast<int>(sprite.frames.size());
		const int startF = std::max(0, matched->startFrame);
		const int endF = matched->endFrame > 0 ? matched->endFrame : numFrames - 1;

		if (endF <= 0)
			return startF < numFrames ? startF : 0;

		float frame = 0.0f;
		if (matched->isSyncFrame)
		{
			frame = std::max(0.0f, modelFrame - static_cast<float>(matched->offsetFrame))
				+ static_cast<float>(startF);
			if (matched->isLoop)
			{
				if (frame >= static_cast<float>(endF))
					frame = static_cast<float>(static_cast<int>(frame) % endF + startF);
			}
			else
			{
				frame = std::min(frame, static_cast<float>(endF));
			}
		}
		else
		{
			if (endF > startF)
			{
				const float progress = std::max(0.0f,
					currentTime * sprite.sprFps * matched->frameRate);
				frame = static_cast<float>(startF) +
					std::fmod(progress, static_cast<float>(endF - startF));
			}
			else
			{
				frame = static_cast<float>(startF % endF + startF);
			}
		}

		int index = static_cast<int>(frame);
		if (index < 0 || index >= numFrames)
			index = 0;
		return index;
	}

	GLuint ModelViewWidget::CurrentBoundSpriteTexture(int part, int texIndex) const
	{
		if (texIndex < 0)
			return 0;
		const std::vector<BoundSprite> *sprites = &boundSprites_;
		const std::vector<std::vector<std::unique_ptr<QOpenGLTexture>>> *textures = &boundSpriteTextures_;
		int sequence = sequenceIndex_;
		float modelFrame = sequenceIndex_ < 0 ? 0.0f : sequenceFrame_;
		if (part >= 0)
		{
			const PartRuntime &runtime = parts_[static_cast<size_t>(part)];
			sprites = &runtime.part.boundSprites;
			textures = &runtime.spriteTextures;
			sequence = runtime.sequence;
			modelFrame = runtime.frame;
		}
		else if (reskinnedTextureIndices_.count(texIndex) != 0 || boundSpriteTexturesDirty_)
			return 0;
		if (textures->size() != sprites->size())
			return 0;

		for (size_t i = 0; i < sprites->size(); ++i)
		{
			const BoundSprite &sprite = (*sprites)[i];
			if (sprite.texIndex != texIndex || sprite.frames.empty())
				continue;
			const int frame = ResolveBoundSpriteFrame(sprite, sequence, modelFrame, ClockSeconds());
			if (frame < 0)
				continue;
			if (frame < static_cast<int>((*textures)[i].size()) &&
				(*textures)[i][static_cast<size_t>(frame)])
				return (*textures)[i][static_cast<size_t>(frame)]->textureId();
			return 0;
		}
		return 0;
	}

	bool ModelViewWidget::NeedsAnimationTimer() const
	{
		if (!model_)
			return false;
		if (HasScrollingTexture())
			return true;
		const auto timeDriven = [](const std::vector<BoundSprite> &sprites, int sequence)
		{
			for (const auto &sprite : sprites)
			{
				if (sprite.frames.empty())
					continue;
				for (const auto &seq : sprite.sequences)
				{
					if (seq.index == sequence && !seq.isSyncFrame)
						return true;
				}
			}
			return false;
		};
		for (const auto &sprite : boundSprites_)
		{
			if (reskinnedTextureIndices_.count(sprite.texIndex) == 0 &&
				timeDriven({ sprite }, sequenceIndex_))
				return true;
		}
		for (const auto &runtime : parts_)
		{
			if (runtime.part.state >= 0 && timeDriven(runtime.part.boundSprites, runtime.sequence))
				return true;
		}
		// Attach effect sprites animate by the clock, or end by it.
		if (effectsVisible_ && sequenceIndex_ >= 0)
		{
			for (const auto &sprite : AttachedSprites(effects_, carried_, *model_,
				sequenceIndex_, effectTime_, loops_))
			{
				if (sprite.sprite->frames.size() > 1 || sprite.life >= 0.0f ||
					(sprite.flags & AttachStep::PlayOnce) != 0)
					return true;
			}
		}
		return false;
	}

	std::vector<int> ModelViewWidget::AnimatedSpriteFrames() const
	{
		std::vector<int> frames;
		if (!model_)
			return frames;
		const float now = ClockSeconds();
		if (HasScrollingTexture())
			frames.push_back(static_cast<int>(now * 60.0f));  // moves on every tick
		for (const auto &sprite : boundSprites_)
		{
			frames.push_back(reskinnedTextureIndices_.count(sprite.texIndex) != 0 ? -2
				: ResolveBoundSpriteFrame(sprite, sequenceIndex_,
					sequenceIndex_ < 0 ? 0.0f : sequenceFrame_, now));
		}
		for (const auto &runtime : parts_)
		{
			for (const auto &sprite : runtime.part.boundSprites)
				frames.push_back(ResolveBoundSpriteFrame(sprite, runtime.sequence, runtime.frame, now));
		}
		if (effectsVisible_ && sequenceIndex_ >= 0)
		{
			for (const auto &sprite : AttachedSprites(effects_, carried_, *model_,
				sequenceIndex_, effectTime_, loops_))
				frames.push_back(AttachedFrame(sprite, effectTime_));
		}
		return frames;
	}

	void ModelViewWidget::UpdateBoundSpriteTimer()
	{
		if (!boundSpriteTimer_)
			return;
		lastBoundSpriteFrames_.clear();
		if (NeedsAnimationTimer())
		{
			if (!boundSpriteTimer_->isActive())
				boundSpriteTimer_->start();
		}
		else
		{
			boundSpriteTimer_->stop();
		}
	}

	void ModelViewWidget::OnBoundSpriteTick()
	{
		if (!NeedsAnimationTimer())
		{
			UpdateBoundSpriteTimer();
			update();  // whatever was still animating has just ended
			return;
		}
		std::vector<int> frames = AnimatedSpriteFrames();
		if (frames != lastBoundSpriteFrames_)
		{
			lastBoundSpriteFrames_ = std::move(frames);
			update();
		}
	}

	GLuint ModelViewWidget::GetEnvCubeTexture(const std::string &cubeName)
	{
		const auto cached = envCubeTextures_.find(cubeName);
		if (cached != envCubeTextures_.end())
			return cached->second;

		auto failed = [&]() -> GLuint
		{
			envCubeTextures_.emplace(cubeName, 0);
			return 0;
		};
		if (!envImageLoader_ || cubeName.empty())
			return failed();

		constexpr int n = 128;
		static const char *const kFaceSuffixes[6] = { "rt", "bk", "lf", "ft", "up", "dn" };
		std::array<QImage, 6> faces;
		for (int face = 0; face < 6; ++face)
		{
			const QString path = QStringLiteral("gfx/env/%1%2.tga")
				.arg(QString::fromStdString(cubeName), QLatin1String(kFaceSuffixes[face]));
			const QImage source = envImageLoader_(path);
			if (source.isNull())
				return failed();
			faces[static_cast<size_t>(face)] = BuildEnvCubeFace(source, face, n);
		}

		GLuint texture = 0;
		glGenTextures(1, &texture);
		if (texture == 0)
			return failed();
		glBindTexture(GL_TEXTURE_CUBE_MAP, texture);
		for (int face = 0; face < 6; ++face)
		{
			glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA8, n, n, 0,
				GL_RGBA, GL_UNSIGNED_BYTE, faces[static_cast<size_t>(face)].constBits());
		}
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
		envCubeTextures_.emplace(cubeName, texture);
		return texture;
	}

	void ModelViewWidget::SetModel(std::shared_ptr<StudioModel> model)
	{
		SetModel(std::move(model), false);
	}

	void ModelViewWidget::SetModel(std::shared_ptr<StudioModel> model, bool firstPerson)
	{
		model_ = std::move(model);
		firstPersonModel_ = firstPerson;
		modelMirrored_ = false;
		cameraMode_ = firstPerson ? CameraMode::FirstPerson : CameraMode::Orbit;
		bodyGroup_.clear();
		activeBodyPart_ = 0;
		skinFamily_ = 0;
		sequenceIndex_ = -1;
		sequenceFrame_ = 0;
		wireframe_ = false;
		gpuBuilt_ = false;
		additiveOverrides_.clear();
		uvOverride_.clear();
		boundSprites_.clear();
		boundSpriteTexturesDirty_ = true;
		reskinnedTextureIndices_.clear();
		lastBoundSpriteFrames_.clear();
		if (boundSpriteTimer_)
			boundSpriteTimer_->stop();
		// The parts own GL textures and buffers: release them with the context.
		meshes_.clear();
		if (!parts_.empty())
		{
			makeCurrent();
			parts_.clear();
			doneCurrent();
		}
		effects_ = ModelEffects();
		textureScrolls_.clear();
		carried_ = AttachState();
		effectTime_ = 0.0f;
		effectStep_ = 0.0f;
		loops_ = 0;
		effectTexturesDirty_ = true;
		// Rest reference pose faces -Y (the default camera at yaw=0 on the +X
		// side sees the character's right profile, +Y side is the back). Orbit
		// to the -Y side so the rest pose opens front-facing, matching the
		// sequence view.
		yaw_ = -90.0f;
		pitch_ = 20.0f;
		distance_ = 120.0f;
		if (model_)
		{
			// Default bodygroup: submodel 0 from every bodypart, as the engine
			// does. This renders the complete character instead of one piece.
			bodyGroup_.resize(model_->BodyParts().size(), 0);
			ComputeBounds(true);

			if (firstPersonModel_ && !model_->Sequences().empty())
			{
				int selected = -1;
				for (int i = 0; i < static_cast<int>(model_->Sequences().size()); ++i)
				{
					const QString label = QString::fromStdString(model_->Sequences()[static_cast<size_t>(i)].label);
					if (label.compare(QStringLiteral("idle"), Qt::CaseInsensitive) == 0)
					{
						selected = i;
						break;
					}
				}
				if (selected < 0)
				{
					for (int i = 0; i < static_cast<int>(model_->Sequences().size()); ++i)
					{
						const QString label = QString::fromStdString(model_->Sequences()[static_cast<size_t>(i)].label);
						if (label.startsWith(QStringLiteral("idle"), Qt::CaseInsensitive)
							&& label.size() > 4 && label.mid(4).toInt() > 0)
						{
							selected = i;
							break;
						}
					}
				}
				if (selected < 0)
				{
					for (int i = 0; i < static_cast<int>(model_->Sequences().size()); ++i)
					{
						if (QString::fromStdString(model_->Sequences()[static_cast<size_t>(i)].label)
							.startsWith(QStringLiteral("idle"), Qt::CaseInsensitive))
						{
							selected = i;
							break;
						}
					}
				}
				if (selected < 0)
					selected = 0;
				sequenceIndex_ = selected;
				sequenceFrame_ = 0;
				model_->ApplyFrame(sequenceIndex_, 0.0f);
				ComputeBounds(false);
			}
		}

		update();
	}

	void ModelViewWidget::SetParts(std::vector<Part> parts)
	{
		makeCurrent();
		meshes_.clear();
		parts_.clear();
		doneCurrent();
		for (auto &part : parts)
		{
			if (!part.model)
				continue;
			PartRuntime runtime;
			runtime.part = std::move(part);
			parts_.push_back(std::move(runtime));
		}
		partTexturesDirty_ = true;
		if (model_)
		{
			// The bones a part copies come from the main model's current pose.
			model_->ApplyFrame(sequenceIndex_, sequenceIndex_ < 0 ? 0.0f : sequenceFrame_);
			PoseParts();
			ComputeBounds(false);
		}
		gpuBuilt_ = false;
		UpdateBoundSpriteTimer();
		update();
	}

	void ModelViewWidget::SetPartState(int part, int state)
	{
		if (part < 0 || part >= static_cast<int>(parts_.size()))
			return;
		PartRuntime &runtime = parts_[static_cast<size_t>(part)];
		if (state >= static_cast<int>(runtime.part.states.size()))
			return;
		runtime.part.state = state;
		runtime.startTime = effectTime_;
		PoseParts();
		gpuBuilt_ = false;
		UpdateBoundSpriteTimer();
		update();
	}

	void ModelViewWidget::SetModelEffects(ModelEffects effects)
	{
		effects_ = std::move(effects);
		carried_ = AttachState();
		effectTexturesDirty_ = true;
		gpuBuilt_ = false;  // the meshes carry the scroll speeds
		// The game always draws a view model before anything else plays, so
		// sprites the draw animation leaves on the weapon are already there.
		if (model_ && firstPersonModel_)
		{
			const auto &sequences = model_->Sequences();
			for (size_t i = 0; i < sequences.size(); ++i)
			{
				if (QString::fromStdString(sequences[i].label).compare(
					QStringLiteral("draw"), Qt::CaseInsensitive) != 0)
					continue;
				CarryAttachedSprites(effects_, carried_, *model_, static_cast<int>(i), 1e6f, 0);
				break;
			}
		}
		UpdateBoundSpriteTimer();
		update();
	}

	void ModelViewWidget::SetEffectsVisible(bool visible)
	{
		effectsVisible_ = visible;
		UpdateBoundSpriteTimer();
		update();
	}

	float ModelViewWidget::ClockSeconds() const
	{
		return boundSpriteClock_.isValid()
			? static_cast<float>(boundSpriteClock_.elapsed()) / 1000.0f : 0.0f;
	}

	float ModelViewWidget::SequenceFps(const StudioModel &model, int sequence) const
	{
		if (sequence < 0 || sequence >= static_cast<int>(model.Sequences().size()))
			return 30.0f;
		const float fps = model.Sequences()[static_cast<size_t>(sequence)].fps;
		return fps > 0.0f ? fps : 30.0f;
	}

	void ModelViewWidget::PoseParts()
	{
		if (!model_)
			return;
		for (auto &runtime : parts_)
		{
			const Part &part = runtime.part;
			if (part.state < 0 || part.state >= static_cast<int>(part.states.size()))
				continue;
			const PartStateChoice &state = part.states[static_cast<size_t>(part.state)];
			const int count = static_cast<int>(part.model->Sequences().size());
			runtime.sequence = -1;
			runtime.frame = 0.0f;
			runtime.loops = 0;
			if (count > 0 && state.sequence < 0)
			{
				runtime.sequence = std::clamp(sequenceIndex_, -1, count - 1);
				if (runtime.sequence >= 0)
				{
					const int frames = part.model->Sequences()[static_cast<size_t>(runtime.sequence)].numframes;
					runtime.frame = std::min(sequenceFrame_, static_cast<float>(std::max(frames - 1, 0)));
					runtime.loops = loops_;
				}
			}
			else if (count > 0)
			{
				runtime.sequence = std::min(state.sequence, count - 1);
				const auto &sequence = part.model->Sequences()[static_cast<size_t>(runtime.sequence)];
				if (sequence.numframes > 1)
				{
					// The part plays on the weapon's clock.
					if (effectTime_ < runtime.startTime)
						runtime.startTime = 0.0f;
					const float last = static_cast<float>(sequence.numframes - 1);
					const float frame = std::max(0.0f, state.startFrame +
						(effectTime_ - runtime.startTime) *
						SequenceFps(*part.model, runtime.sequence) * state.frameRate);
					if ((sequence.flags & 1) != 0)
					{
						runtime.loops = static_cast<int>(frame / last);
						runtime.frame = std::fmod(frame, last);
					}
					else
						runtime.frame = std::min(frame, last);
				}
			}
			part.model->ApplyFrame(runtime.sequence, runtime.frame, model_.get());
		}
	}

	std::vector<ModelViewWidget::AttachedSprite> ModelViewWidget::AttachedSprites(
		const ModelEffects &effects, const AttachState &carried,
		const StudioModel &model, int sequence, float time, int loops,
		const EffectSprite **lastSkipOut) const
	{
		std::vector<AttachedSprite> shown = carried.sprites;
		const EffectSprite *lastSkip = carried.lastSkip;
		if (sequence >= 0 && sequence < static_cast<int>(effects.sequences.size()))
		{
			const int frames = model.Sequences()[static_cast<size_t>(sequence)].numframes;
			const float cycle = static_cast<float>(std::max(frames - 1, 1)) / SequenceFps(model, sequence);
			const auto removeSprites = [&shown](bool persistentToo)
			{
				shown.erase(std::remove_if(shown.begin(), shown.end(), [persistentToo](const AttachedSprite &s)
					{ return persistentToo || (s.flags & AttachStep::Persistent) == 0; }), shown.end());
			};
			for (const AttachStep &step : effects.sequences[static_cast<size_t>(sequence)].attach)
			{
				const float born = step.delay + (step.eachLoop ? static_cast<float>(loops) * cycle : 0.0f);
				if (born > time)
					continue;
				if (step.remove)
				{
					removeSprites(step.removePersistent);
					continue;
				}
				// "Skip if last": not again while it is the last such sprite
				// added. Once it is gone from the weapon it is added anyway,
				// or browsing the animations would leave the weapon bare.
				if (step.skipIfLast)
				{
					if (step.sprite.get() == lastSkip && std::any_of(shown.begin(), shown.end(),
						[&step](const AttachedSprite &s) { return s.sprite == step.sprite; }))
						continue;
					lastSkip = step.sprite.get();
				}
				if ((step.flags & AttachStep::KeepOthers) == 0)
					removeSprites(false);
				const bool one = (step.flags & AttachStep::OneAttachment) != 0;
				const int first = one ? step.attachment : 0;
				const int end = one ? step.attachment + 1 : step.attachment;
				for (int i = first; i < end; ++i)
				{
					// The game would keep both; one copy avoids additive
					// sprites getting brighter with every repeat.
					const auto same = std::find_if(shown.begin(), shown.end(), [&](const AttachedSprite &s)
						{ return s.sprite == step.sprite && s.attachment == i && s.scale == step.scale; });
					if (same != shown.end())
						shown.erase(same);
					shown.push_back({ step.sprite, i, step.scale, step.fps, step.life, born, step.flags });
				}
			}
		}
		if (lastSkipOut)
			*lastSkipOut = lastSkip;
		// Drop the ones whose time is over.
		shown.erase(std::remove_if(shown.begin(), shown.end(), [this, time](const AttachedSprite &s)
			{
				const float age = AttachedAge(s, time);
				if (s.life >= 0.0f && age >= s.life)
					return true;
				return (s.flags & AttachStep::PlayOnce) != 0 &&
					static_cast<int>(age * s.fps) >= static_cast<int>(s.sprite->frames.size());
			}), shown.end());
		return shown;
	}

	float ModelViewWidget::AttachedAge(const AttachedSprite &sprite, float time) const
	{
		return sprite.bornOnClock >= 0.0f ? ClockSeconds() - sprite.bornOnClock : time - sprite.born;
	}

	// The frame shown now; a sprite of one frame never changes it.
	int ModelViewWidget::AttachedFrame(const AttachedSprite &sprite, float time) const
	{
		const int count = static_cast<int>(sprite.sprite->frames.size());
		if ((sprite.flags & AttachStep::PlayOnce) != 0)
			return std::min(static_cast<int>(AttachedAge(sprite, time) * sprite.fps), count - 1);
		const int offset = (sprite.flags & AttachStep::RandomStart) != 0 ? sprite.attachment * 7 : 0;
		return (static_cast<int>(ClockSeconds() * sprite.fps) + offset) % count;
	}

	// As in the game, attach sprites stay on the weapon when another animation
	// starts: until a step there removes them, or until their own time is over.
	void ModelViewWidget::CarryAttachedSprites(const ModelEffects &effects,
		AttachState &carried, const StudioModel &model,
		int sequence, float time, int loops) const
	{
		const EffectSprite *lastSkip = carried.lastSkip;
		std::vector<AttachedSprite> shown = AttachedSprites(effects, carried, model, sequence,
			time, loops, &lastSkip);
		for (AttachedSprite &s : shown)
		{
			const bool ends = s.life >= 0.0f || (s.flags & AttachStep::PlayOnce) != 0;
			if (ends && s.bornOnClock < 0.0f)
				s.bornOnClock = std::max(ClockSeconds() - (time - s.born), 0.0f);
			s.born = 0.0f;
		}
		carried.sprites = std::move(shown);
		carried.lastSkip = lastSkip;
	}

	void ModelViewWidget::CollectSprites(const StudioModel &model, const ModelEffects &effects,
		const AttachState &carried, int sequence, float frame,
		float time, int loops, bool mainModel, std::vector<SpriteQuad> &quads) const
	{
		if (sequence < 0 || sequence >= static_cast<int>(effects.sequences.size()) ||
			sequence >= static_cast<int>(model.Sequences().size()))
			return;

		const float fps = SequenceFps(model, sequence);
		const int numframes = model.Sequences()[static_cast<size_t>(sequence)].numframes;
		const float cycle = static_cast<float>(std::max(numframes - 1, 1)) / fps;
		const auto &events = effects.sequences[static_cast<size_t>(sequence)].events;
		for (size_t i = 0; i < events.size(); ++i)
		{
			const EventSprite &event = events[i];
			const float sinceEvent = (frame - static_cast<float>(event.frame)) / fps;
			// A sprite outlasts the round it was made in, so short animations
			// show the ones of earlier rounds too, newest first.
			const int oldest = std::min(loops, event.life <= 2.0f ? 8 : 1);
			for (int back = 0; back <= oldest; ++back)
			{
				float elapsed = sinceEvent + static_cast<float>(back) * cycle;
				if (elapsed < -0.0001f)
					continue;  // not fired yet in this round
				const int loop = loops - back;
				elapsed = std::max(elapsed, 0.0f);
				// At least one frame: also when playback stepped over its time.
				if (elapsed >= std::max({ event.life, effectStep_ - 0.0001f, 0.001f }))
					break;
				if (event.every > 1 &&
					(loop * event.callsPerRun + event.call) % event.every != 0)
					continue;

				// Stays the same while this sprite lives.
				const unsigned seed = (static_cast<unsigned>(i) + 1u) * 2654435761u ^
					static_cast<unsigned>(loop) * 40503u ^ static_cast<unsigned>(sequence) * 9176u;
				const int count = static_cast<int>(event.sprite->frames.size());
				int spriteFrame = event.randomStart ? static_cast<int>((seed >> 4) % static_cast<unsigned>(count)) : 0;
				if (event.animate)
				{
					spriteFrame += static_cast<int>(elapsed * event.frameRate + 0.001f);
					if (spriteFrame >= count)
					{
						if (!event.loop)
							continue;
						spriteFrame %= count;
					}
				}

				SpriteQuad quad;
				const bool follows = event.followAttachment >= 0;
				bool placed = false;
				if (follows)
					placed = model.CurrentAttachmentPosition(event.followAttachment, quad.origin);
				else if (mainModel)  // where the attachment was when the event fired
					placed = model.AttachmentPosition(sequence, static_cast<float>(event.frame),
						event.spawnAttachment, quad.origin);
				else
					placed = model.CurrentAttachmentPosition(event.spawnAttachment, quad.origin);
				if (!placed)
					continue;
				quad.origin.z += event.rise * elapsed;
				if (event.circle > 0.0f)
				{
					const float angle = elapsed * 5.0f + static_cast<float>(seed % 628u) / 100.0f;
					quad.origin.x += std::sin(angle) * event.circle;
					quad.origin.y += std::cos(angle) * event.circle;
				}
				quad.sprite = event.sprite.get();
				quad.frame = spriteFrame;
				quad.scale = event.scale;
				quad.roll = event.rollRange > 0
					? static_cast<float>((seed >> 12) % static_cast<unsigned>(event.rollRange)) : 0.0f;
				quad.alphaBlend = event.alphaBlend;
				quad.onTop = event.onTop;
				quads.push_back(quad);
			}
		}

		for (const AttachedSprite &attached : AttachedSprites(effects, carried, model, sequence, time, loops))
		{
			SpriteQuad quad;
			if (!model.CurrentAttachmentPosition(attached.attachment, quad.origin))
				continue;
			quad.frame = AttachedFrame(attached, time);
			quad.sprite = attached.sprite.get();
			quad.scale = attached.scale;
			quad.amount = 250.0f / 255.0f;
			quad.alphaBlend = (attached.flags & AttachStep::AlphaBlend) != 0;
			quad.onTop = (attached.flags & AttachStep::OnTop) != 0;
			quads.push_back(quad);
		}
	}

	std::vector<ModelViewWidget::SpriteQuad> ModelViewWidget::CollectAllSprites() const
	{
		std::vector<SpriteQuad> quads;
		if (!model_ || !effectsVisible_ || sequenceIndex_ < 0)
			return quads;
		CollectSprites(*model_, effects_, carried_, sequenceIndex_, sequenceFrame_,
			effectTime_, loops_, true, quads);
		for (const auto &runtime : parts_)
		{
			if (runtime.part.state < 0)
				continue;
			CollectSprites(*runtime.part.model, runtime.part.effects, runtime.carried,
				runtime.sequence, runtime.frame, effectTime_, runtime.loops, false, quads);
		}
		// Sprites drawn over the model come last.
		std::stable_partition(quads.begin(), quads.end(),
			[](const SpriteQuad &quad) { return !quad.onTop; });
		return quads;
	}

	void ModelViewWidget::DrawSprites(bool capture)
	{
		if (!spriteProgram_ || wireframe_)
			return;
		const std::vector<SpriteQuad> quads = CollectAllSprites();
		if (quads.empty())
			return;

		// The camera's right and up axes in model space.
		QVector3D right(viewModel_(0, 0), viewModel_(0, 1), viewModel_(0, 2));
		QVector3D up(viewModel_(1, 0), viewModel_(1, 1), viewModel_(1, 2));
		const float modelScale = right.length();
		if (modelScale <= 0.0f)
			return;
		right /= modelScale;
		up.normalize();

		spriteProgram_->bind();
		spriteProgram_->setUniformValue("uMvp", mvp_);
		spriteProgram_->setUniformValue("uTexture", 0);
		spriteVao_.bind();
		spriteVbo_.bind();
		glActiveTexture(GL_TEXTURE0);
		glEnable(GL_BLEND);
		glDepthMask(GL_FALSE);
		glDisable(GL_CULL_FACE);

		for (const SpriteQuad &quad : quads)
		{
			const auto &frames = quad.sprite->frames;
			const EffectSprite::Frame &frame = frames[static_cast<size_t>(
				std::clamp(quad.frame, 0, static_cast<int>(frames.size()) - 1))];
			if (frame.image.isNull())
				continue;
			auto &texture = effectTextures_[&frame];
			if (!texture)
				texture = UploadTexture(frame.image);

			const float roll = qDegreesToRadians(quad.roll);
			const QVector3D rolledRight = right * std::cos(roll) + up * std::sin(roll);
			const QVector3D rolledUp = up * std::cos(roll) - right * std::sin(roll);
			const float scale = quad.scale / modelScale;
			const QVector3D origin(quad.origin.x, quad.origin.y, quad.origin.z);
			const QVector3D left = rolledRight * (frame.left * scale);
			const QVector3D rightEdge = rolledRight * ((frame.left + frame.image.width()) * scale);
			const QVector3D top = rolledUp * (frame.up * scale);
			const QVector3D bottom = rolledUp * ((frame.up - frame.image.height()) * scale);
			const QVector3D corners[4] = { origin + left + top, origin + rightEdge + top,
				origin + left + bottom, origin + rightEdge + bottom };
			const float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } };
			float vertices[20];
			for (int i = 0; i < 4; ++i)
			{
				vertices[i * 5 + 0] = corners[i].x();
				vertices[i * 5 + 1] = corners[i].y();
				vertices[i * 5 + 2] = corners[i].z();
				vertices[i * 5 + 3] = uv[i][0];
				vertices[i * 5 + 4] = uv[i][1];
			}
			spriteVbo_.write(0, vertices, sizeof(vertices));

			// Same blending rules as the mesh passes, see DrawScene.
			if (quad.onTop)
				glDisable(GL_DEPTH_TEST);
			else
				glEnable(GL_DEPTH_TEST);
			glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
			if (quad.alphaBlend)
			{
				if (capture)
					glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
				else
					glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
			}
			else if (capture)
			{
				glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
				glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
			}
			else
				glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);

			spriteProgram_->setUniformValue("uAmount", quad.amount);
			spriteProgram_->setUniformValue("uIgnoreAlpha",
				!quad.alphaBlend && quad.sprite->ignoreAlphaWhenAdditive ? 1.0f : 0.0f);
			spriteProgram_->setUniformValue("uGlowCapture",
				capture && !quad.alphaBlend ? 1.0f : 0.0f);
			texture->bind(0);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}

		spriteVbo_.release();
		spriteVao_.release();
		spriteProgram_->release();
		glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glEnable(GL_DEPTH_TEST);
		glEnable(GL_CULL_FACE);
		glDepthMask(GL_TRUE);
		glDisable(GL_BLEND);
	}

	void ModelViewWidget::SetModelMirrored(bool mirrored)
	{
		if (modelMirrored_ == mirrored)
			return;
		modelMirrored_ = mirrored;
		update();
	}

	void ModelViewWidget::SetCameraMode(CameraMode mode)
	{
		if (mode == CameraMode::FirstPerson && !firstPersonModel_)
			return;
		if (cameraMode_ == mode)
			return;
		if (mode == CameraMode::Orbit && cameraMode_ == CameraMode::FirstPerson)
		{
			// Leaving first person for the orbit camera: re-frame the posed
			// model. View models have their distance computed from the rest
			// pose in SetModel; an idle pose with far-away effect meshes can
			// leave that distance inside or far from the visible geometry.
			cameraMode_ = mode;
			yaw_ = -90.0f;
			pitch_ = 20.0f;
			ComputeBounds(true);
			emit CameraModeChanged(static_cast<int>(cameraMode_));
			update();
			return;
		}
		cameraMode_ = mode;
		emit CameraModeChanged(static_cast<int>(cameraMode_));
		update();
	}

	void ModelViewWidget::SetFirstPersonFieldOfView(float fov)
	{
		firstPersonFov_ = std::clamp(fov, 30.0f, 120.0f);
		emit FirstPersonFieldOfViewChanged(firstPersonFov_);
		update();
	}

	void ModelViewWidget::LeaveFirstPerson()
	{
		if (cameraMode_ != CameraMode::FirstPerson)
			return;

		cameraMode_ = CameraMode::Orbit;
		yaw_ = -90.0f;
		pitch_ = 20.0f;
		ComputeBounds(true);
		emit CameraModeChanged(static_cast<int>(cameraMode_));
	}

	void ModelViewWidget::Clear()
	{
		SetModel(nullptr);
	}

	int ModelViewWidget::BodyPartCount() const
	{
		return model_ ? static_cast<int>(model_->BodyParts().size()) : 0;
	}

	int ModelViewWidget::SubModelCount(int bodyPart) const
	{
		if (!model_ || bodyPart < 0 ||
			bodyPart >= static_cast<int>(model_->BodyParts().size()))
			return 0;
		return static_cast<int>(model_->BodyParts()[static_cast<size_t>(bodyPart)].models.size());
	}

	int ModelViewWidget::CurrentBodyPart() const
	{
		return activeBodyPart_;
	}

	int ModelViewWidget::CurrentSubModel(int bodyPart) const
	{
		if (bodyPart < 0 || bodyPart >= static_cast<int>(bodyGroup_.size()))
			return 0;
		return bodyGroup_[static_cast<size_t>(bodyPart)];
	}

	void ModelViewWidget::SetBodyPart(int index)
	{
		activeBodyPart_ = index;
	}

	void ModelViewWidget::SetSubModel(int bodyPart, int subModel)
	{
		if (bodyPart < 0 || bodyPart >= static_cast<int>(bodyGroup_.size()))
			return;
		const int count = SubModelCount(bodyPart);
		if (subModel < 0 || subModel >= count)
			return;
		if (bodyGroup_[static_cast<size_t>(bodyPart)] == subModel)
			return;
		bodyGroup_[static_cast<size_t>(bodyPart)] = subModel;
		gpuBuilt_ = false;
		update();
	}

	int ModelViewWidget::SkinFamilyCount() const
	{
		return model_ ? model_->SkinFamilyCount() : 0;
	}

	int ModelViewWidget::CurrentSkinFamily() const
	{
		return skinFamily_;
	}

	void ModelViewWidget::SetSkinFamily(int index)
	{
		skinFamily_ = index;
		gpuBuilt_ = false;
		update();
	}

	void ModelViewWidget::SetWireframe(bool enabled)
	{
		wireframe_ = enabled;
		update();
	}

	void ModelViewWidget::ResetView()
	{
		if (cameraMode_ == CameraMode::FirstPerson || firstPersonModel_)
		{
			cameraMode_ = CameraMode::FirstPerson;
			firstPersonFov_ = 74.0f;
			emit CameraModeChanged(static_cast<int>(cameraMode_));
			emit FirstPersonFieldOfViewChanged(firstPersonFov_);
			update();
			return;
		}

		cameraMode_ = CameraMode::Orbit;
		// Same default orbit angle SetModel() starts a fresh model at (see
		// the comment there about why -90/20, not 0/20).
		yaw_ = -90.0f;
		pitch_ = 20.0f;
		ComputeBounds(/*resetDistance=*/true); // Reads from model_ geometry directly, so this is unaffected by any pan drift.
		update();
	}

	bool ModelViewWidget::IsTextureAdditive(int textureIndex) const
	{
		return AdditiveSourceFor(textureIndex) != AdditiveSource::None;
	}

	ModelViewWidget::AdditiveSource ModelViewWidget::AdditiveSourceFor(int textureIndex) const
	{
		const auto overrideIt = additiveOverrides_.find(textureIndex);
		if (overrideIt != additiveOverrides_.end())
			return overrideIt->second ? AdditiveSource::ManualOverride : AdditiveSource::None;

		if (!model_ || textureIndex < 0 || textureIndex >= static_cast<int>(model_->Textures().size()))
			return AdditiveSource::None;

		return AdditiveFromTexture(model_->Textures()[static_cast<size_t>(textureIndex)]);
	}

	bool ModelViewWidget::IsTextureAlphaBlend(int textureIndex) const
	{
		if (additiveOverrides_.count(textureIndex) != 0)
			return false;
		if (!model_ || textureIndex < 0 ||
			textureIndex >= static_cast<int>(model_->Textures().size()))
			return false;
		const auto &tex = model_->Textures()[static_cast<size_t>(textureIndex)];
		return tex.paintHasNameState && tex.paintBlend == StudioModel::TextureBlendMode::Alpha;
	}

	void ModelViewWidget::SetTextureForceAdditive(int textureIndex, bool force)
	{
		additiveOverrides_[textureIndex] = force;

		// Meshes already built (GPU buffers/textures don't need touching,
		// just which render pass each one belongs to) -- update in place
		// rather than a full rebuild. If nothing's been built yet, the next
		// BuildGpuMeshes() will pick this up via IsTextureAdditive() anyway.
		for (auto &gpu : meshes_)
		{
			if (gpu->part < 0 && gpu->texture == textureIndex)
			{
				gpu->additive = IsTextureAdditive(gpu->texture);
				gpu->alphaBlend = !gpu->additive && IsTextureAlphaBlend(gpu->texture);
			}
		}

		update();
	}

	bool ModelViewWidget::HasManualAdditiveOverride(int textureIndex) const
	{
		return additiveOverrides_.count(textureIndex) > 0;
	}

	void ModelViewWidget::SetLightAngles(float yawDegrees, float pitchDegrees)
	{
		lightYaw_ = yawDegrees;
		lightPitch_ = pitchDegrees;
		update();
	}

	void ModelViewWidget::ReloadTextures()
	{
		if (!model_)
			return;
		partTexturesDirty_ = true;
		// External textures swapped in after SetModel need the GPU side rebuilt:
		// BuildGpuMeshes uploads each StudioModel::Texture to a QOpenGLTexture
		// once per build, so flip the dirty flag to rebuild on the next paint.
		gpuBuilt_ = false;
		update();
	}

	void ModelViewWidget::SetTextureUvOverride(int index, int width, int height)
	{
		if (index < 0 || width <= 0 || height <= 0)
			return;
		if (static_cast<int>(uvOverride_.size()) <= index)
			uvOverride_.resize(static_cast<size_t>(index) + 1);
		uvOverride_[static_cast<size_t>(index)] = QSize(width, height);
		gpuBuilt_ = false;
		update();
	}

	void ModelViewWidget::ClearTextureUvOverrides()
	{
		if (uvOverride_.empty())
			return;
		uvOverride_.clear();
		gpuBuilt_ = false;
		update();
	}

	int ModelViewWidget::SequenceCount() const
	{
		return model_ ? static_cast<int>(model_->Sequences().size()) : 0;
	}

	const std::string &ModelViewWidget::SequenceLabel(int index)
	{
		static const std::string kEmpty;
		if (!model_ || index < 0 ||
			index >= static_cast<int>(model_->Sequences().size()))
			return kEmpty;
		return model_->Sequences()[static_cast<size_t>(index)].label;
	}

	int ModelViewWidget::CurrentSequenceFrames() const
	{
		if (!model_ || sequenceIndex_ < 0 ||
			sequenceIndex_ >= static_cast<int>(model_->Sequences().size()))
			return 0;
		return std::max(model_->Sequences()[static_cast<size_t>(sequenceIndex_)].numframes, 0);
	}

	void ModelViewWidget::SetSequence(int index)
	{
		if (sequenceIndex_ == index)
			return;
		if (model_)
		{
			CarryAttachedSprites(effects_, carried_, *model_, sequenceIndex_, effectTime_, loops_);
			for (auto &runtime : parts_)
				CarryAttachedSprites(runtime.part.effects, runtime.carried, *runtime.part.model,
					runtime.sequence, effectTime_, runtime.loops);
		}
		sequenceIndex_ = index;
		sequenceFrame_ = 0.0f;
		effectTime_ = 0.0f;
		effectStep_ = 0.0f;
		loops_ = 0;
		for (auto &runtime : parts_)
			runtime.startTime = 0.0f;
		// Sequences' blended rest-frame faces +X, so look from the +X side;
		// the raw rest reference pose faces -Y instead, so orbit back there.
		yaw_ = (index < 0) ? -90.0f : 0.0f;
		ApplyPose();
		UpdateBoundSpriteTimer();
		// Establish the pivot once for the newly selected sequence. Do not do
		// this for every frame: root motion and pose bounds would move the camera.
		ComputeBounds(false);
	}

	void ModelViewWidget::SetSequenceFrame(float frame, int loops, bool playing)
	{
		const int frames = CurrentSequenceFrames();
		if (frames > 0)
			frame = std::clamp(frame, 0.0f, static_cast<float>(frames - 1));
		if (frame < 0)
			frame = 0;
		if (std::abs(sequenceFrame_ - frame) < 0.0001f && loops == loops_)
			return;
		sequenceFrame_ = frame;
		loops_ = std::max(loops, 0);
		const float previousTime = effectTime_;
		if (model_ && sequenceIndex_ >= 0)
		{
			const float fps = SequenceFps(*model_, sequenceIndex_);
			effectTime_ = (static_cast<float>(loops_) * std::max(frames - 1, 1) + frame) / fps;
		}
		effectStep_ = playing ? std::max(effectTime_ - previousTime, 0.0f) : 0.0f;
		ApplyPose();
		if (boundSpriteTimer_ && !boundSpriteTimer_->isActive())
			UpdateBoundSpriteTimer();
	}

	void ModelViewWidget::ApplyPose()
	{
		if (!model_)
			return;
		// Re-skin the model into the requested sequence pose.
		model_->ApplyFrame(sequenceIndex_,
			sequenceIndex_ < 0 ? 0.0f : static_cast<float>(sequenceFrame_));
		PoseParts();
		gpuBuilt_ = false;  // rebuild vertex data next paint
		update();
	}

	void ModelViewWidget::ComputeBounds(bool resetDistance)
	{
		if (!model_)
		{
			centerX_ = centerY_ = centerZ_ = 0.0f;
			radius_ = 60.0f;
			if (resetDistance)
				distance_ = radius_ * 3.0f;
			return;
		}

		float minX = 0, minY = 0, minZ = 0, maxX = 0, maxY = 0, maxZ = 0;
		bool first = true;
		std::vector<const StudioModel *> models{ model_.get() };
		for (const auto &runtime : parts_)
			models.push_back(runtime.part.model.get());
		for (const StudioModel *model : models)
		for (const auto &bp : model->BodyParts())
		{
			for (const auto &sub : bp.models)
			{
				for (const auto &mesh : sub.meshes)
				{
					for (const auto &tri : mesh.triangles)
					{
						const StudioModel::Vec3 pts[3] = { tri.a, tri.b, tri.c };
						for (const auto &p : pts)
						{
							if (first)
							{
								minX = maxX = p.x;
								minY = maxY = p.y;
								minZ = maxZ = p.z;
								first = false;
							}
							else
							{
								minX = std::min(minX, p.x);
								maxX = std::max(maxX, p.x);
								minY = std::min(minY, p.y);
								maxY = std::max(maxY, p.y);
								minZ = std::min(minZ, p.z);
								maxZ = std::max(maxZ, p.z);
							}
						}
					}
				}
			}
		}

		if (!first)
		{
			centerX_ = (minX + maxX) * 0.5f;
			centerY_ = (minY + maxY) * 0.5f;
			centerZ_ = (minZ + maxZ) * 0.5f;
			radius_ = std::max({ maxX - minX, maxY - minY, maxZ - minZ }) * 0.5f;
			if (radius_ < 1.0f)
				radius_ = 1.0f;
		}
		else
		{
			centerX_ = centerY_ = centerZ_ = 0.0f;
			radius_ = 60.0f;
		}
		if (resetDistance)
			distance_ = radius_ * 3.0f;
	}

	bool ModelViewWidget::ModelBounds(float &minX, float &minY, float &minZ,
		float &maxX, float &maxY, float &maxZ) const
	{
		if (!model_ || model_->BodyParts().empty())
			return false;
		minX = centerX_ - radius_;
		minY = centerY_ - radius_;
		minZ = centerZ_ - radius_;
		maxX = centerX_ + radius_;
		maxY = centerY_ + radius_;
		maxZ = centerZ_ + radius_;
		return true;
	}

	void ModelViewWidget::initializeGL()
	{
		initializeOpenGLFunctions();
		glEnable(GL_DEPTH_TEST);
		glEnable(GL_CULL_FACE);
		// Studio models wind triangles clockwise (when viewed from outside),
		// opposite of OpenGL's default CCW front-face convention. HLAM renders
		// them with glCullFace(GL_FRONT) so we must cull the front faces and
		// keep the outward-facing (CW) surfaces visible.
		glCullFace(GL_FRONT);
		glClearColor(0.16f, 0.18f, 0.20f, 1.0f);

		program_ = std::make_unique<QOpenGLShaderProgram>();
		program_->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader);
		program_->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader);
		program_->link();

		mvpLoc_ = program_->uniformLocation("uMvp");
		normalMatrixLoc_ = program_->uniformLocation("uNormalMatrix");
		viewModelMatrixLoc_ = program_->uniformLocation("uViewModel");
		envMatrixLoc_ = program_->uniformLocation("uEnvMatrix");
		useEnvLoc_ = program_->uniformLocation("uUseEnv");
		envCubeLoc_ = program_->uniformLocation("uEnvCube");
		envAddBrightLoc_ = program_->uniformLocation("uEnvAddBright");
		lightDirLoc_ = program_->uniformLocation("uLightDir");
		fillLightDirLoc_ = program_->uniformLocation("uFillLightDir");
		unlitLoc_ = program_->uniformLocation("uUnlit");
		chromeLoc_ = program_->uniformLocation("uChrome");
		texLoc_ = program_->uniformLocation("uTexture");
		useTexLoc_ = program_->uniformLocation("uUseTex");
		colorLoc_ = program_->uniformLocation("uColor");
		alphaModeLoc_ = program_->uniformLocation("uAlphaMode");
		alphaTestLoc_ = program_->uniformLocation("uAlphaTest");
		uvOffsetLoc_ = program_->uniformLocation("uUvOffset");

		spriteProgram_ = std::make_unique<QOpenGLShaderProgram>();
		spriteProgram_->addShaderFromSourceCode(QOpenGLShader::Vertex, kSpriteVertexShader);
		spriteProgram_->addShaderFromSourceCode(QOpenGLShader::Fragment, kSpriteFragmentShader);
		spriteProgram_->link();
		spriteVao_.create();
		spriteVao_.bind();
		spriteVbo_.create();
		spriteVbo_.bind();
		spriteVbo_.setUsagePattern(QOpenGLBuffer::DynamicDraw);
		spriteVbo_.allocate(20 * sizeof(float));
		spriteProgram_->enableAttributeArray("aPosition");
		spriteProgram_->setAttributeBuffer("aPosition", GL_FLOAT, 0, 3, 5 * sizeof(float));
		spriteProgram_->enableAttributeArray("aTexCoord");
		spriteProgram_->setAttributeBuffer("aTexCoord", GL_FLOAT, 3 * sizeof(float), 2, 5 * sizeof(float));
		spriteVao_.release();
		spriteVbo_.release();
	}

	void ModelViewWidget::BuildGpuMeshes()
	{
		meshes_.clear();
		textures_.clear();
		if (!model_ || !program_)
			return;

		// Part textures are uploaded only when the parts change.
		for (auto &runtime : parts_)
		{
			if (!partTexturesDirty_ && runtime.textures.size() == runtime.part.model->Textures().size())
				continue;
			runtime.textures.clear();
			for (const auto &tex : runtime.part.model->Textures())
				runtime.textures.push_back(UploadTexture(tex.image));
			runtime.spriteTextures.clear();
			for (const auto &sprite : runtime.part.boundSprites)
			{
				auto &dst = runtime.spriteTextures.emplace_back();
				for (const QImage &image : sprite.frames)
					dst.push_back(image.isNull() ? nullptr : UploadTexture(image));
			}
		}
		partTexturesDirty_ = false;

		// Build textures once (shared across bodyparts).
		// The parser stores pixels in file order (row 0 first), and HLAM uploads
		// them unchanged so that file row 0 lands at t=0. Do not mirror vertically,
		// otherwise the texture maps upside-down and the wrong regions appear on
		// each body part.
		for (const auto &tex : model_->Textures())
		{
			auto glTex = std::make_unique<QOpenGLTexture>(tex.image);
			glTex->setMinificationFilter(QOpenGLTexture::Linear);
			glTex->setMagnificationFilter(QOpenGLTexture::Linear);
			glTex->setWrapMode(QOpenGLTexture::ClampToEdge);
			textures_.push_back(std::move(glTex));
		}

		// Build the sprite frames for model JSON bindSpr entries once (the
		// textures do not depend on model textures or paint/hand overrides).
		if (boundSpriteTexturesDirty_ ||
			boundSpriteTextures_.size() != boundSprites_.size())
		{
			boundSpriteTextures_.clear();
			boundSpriteTextures_.resize(boundSprites_.size());
			for (size_t si = 0; si < boundSprites_.size(); ++si)
			{
				const auto &frames = boundSprites_[si].frames;
				auto &dst = boundSpriteTextures_[si];
				dst.resize(frames.size());
				for (size_t fi = 0; fi < frames.size(); ++fi)
				{
					if (frames[fi].isNull())
						continue;
					auto glTex = std::make_unique<QOpenGLTexture>(frames[fi]);
					glTex->setMinificationFilter(QOpenGLTexture::Linear);
					glTex->setMagnificationFilter(QOpenGLTexture::Linear);
					glTex->setWrapMode(QOpenGLTexture::ClampToEdge);
					dst[fi] = std::move(glTex);
				}
			}
			boundSpriteTexturesDirty_ = false;
		}

		BuildMeshes(*model_, -1);
		for (size_t i = 0; i < parts_.size(); ++i)
		{
			if (parts_[i].part.state >= 0)
				BuildMeshes(*parts_[i].part.model, static_cast<int>(i));
		}
	}

	void ModelViewWidget::BuildMeshes(const StudioModel &model, int part)
	{
		const PartStateChoice *state = nullptr;
		int mainBody = 0;
		if (part >= 0)
		{
			const Part &chosen = parts_[static_cast<size_t>(part)].part;
			state = &chosen.states[static_cast<size_t>(chosen.state)];
			for (size_t i = 0; i < bodyGroup_.size() && i < model_->BodyParts().size(); ++i)
				mainBody += bodyGroup_[i] * model_->BodyParts()[i].base;
		}
		const int family = state == nullptr || state->skin < 0 ? skinFamily_ : state->skin;

		// Render all bodyparts together (bodygroups), each picking the selected
		// submodel. This composes the complete model.
		for (int bpIndex = 0; bpIndex < static_cast<int>(model.BodyParts().size()); ++bpIndex)
		{
			const auto &bp = model.BodyParts()[static_cast<size_t>(bpIndex)];
			int subIndex = 0;
			if (state != nullptr)
			{
				const int body = state->body < 0 ? mainBody : state->body;
				if (!bp.models.empty())
					subIndex = (body / std::max(bp.base, 1)) % static_cast<int>(bp.models.size());
			}
			else if (bpIndex < static_cast<int>(bodyGroup_.size()))
				subIndex = bodyGroup_[static_cast<size_t>(bpIndex)];
			if (subIndex < 0 || subIndex >= static_cast<int>(bp.models.size()))
				continue;
			const auto &sub = bp.models[static_cast<size_t>(subIndex)];
			for (const auto &mesh : sub.meshes)
			{
				if (mesh.triangles.empty())
					continue;
				int texIndex = SkinTexture(model, family, mesh.skinref);
				// Normalize texel UVs by the resolved texture's width/height
				// (version 2026 meshes already carry 0..1 coordinates).
				float uScale = 1.0f, vScale = 1.0f;
				const bool known = texIndex >= 0 && texIndex < static_cast<int>(model.Textures().size());
				if (known)
				{
					const StudioModel::Texture &source = model.Textures()[static_cast<size_t>(texIndex)];
					if (part < 0 && texIndex < static_cast<int>(uvOverride_.size()) &&
						uvOverride_[static_cast<size_t>(texIndex)].width() > 0 &&
						uvOverride_[static_cast<size_t>(texIndex)].height() > 0)
					{
						// The replacement image keeps its own width/height (so
						// the texture panel shows the real picture), but the
						// game divides UVs by the hand table's coordinate size.
						StudioModel::Texture adjusted = source;
						adjusted.width = uvOverride_[static_cast<size_t>(texIndex)].width();
						adjusted.height = uvOverride_[static_cast<size_t>(texIndex)].height();
						StudioModel::TexCoordScale(mesh, &adjusted, uScale, vScale);
					}
					else
						StudioModel::TexCoordScale(mesh, &source, uScale, vScale);
				}

				// A part texture that the main model also has, repainted there
				// by a weapon paint, is drawn with the paint too.
				int owner = part;
				const StudioModel *ownerModel = &model;
				if (part >= 0 && known)
				{
					for (const int index : reskinnedTextureIndices_)
					{
						if (index < 0 || index >= static_cast<int>(model_->Textures().size()) ||
							QString::fromStdString(model_->Textures()[static_cast<size_t>(index)].name).compare(
								QString::fromStdString(model.Textures()[static_cast<size_t>(texIndex)].name),
								Qt::CaseInsensitive) != 0)
							continue;
						owner = -1;
						ownerModel = model_.get();
						texIndex = index;
						break;
					}
				}

				const bool hasTexture = texIndex >= 0 &&
					texIndex < static_cast<int>(ownerModel->Textures().size());
				auto gpu = std::make_unique<GpuMesh>();
				gpu->texture = texIndex;
				gpu->part = owner;
				if (owner < 0)
				{
					gpu->additive = IsTextureAdditive(texIndex);
					gpu->alphaBlend = !gpu->additive && IsTextureAlphaBlend(texIndex);
				}
				else if (hasTexture)
					gpu->additive = AdditiveFromTexture(
						ownerModel->Textures()[static_cast<size_t>(texIndex)]) != AdditiveSource::None;
				gpu->chrome = hasTexture &&
					(ownerModel->Textures()[static_cast<size_t>(texIndex)].flags & 0x02) != 0;
				// Flowing textures: the model's own JSON first, else what the
				// weapon's code sets for the whole bodypart (never chrome).
				if (known)
				{
					const auto &scrolls = part < 0
						? textureScrolls_ : parts_[static_cast<size_t>(part)].part.scrolls;
					const int sequence = part < 0
						? sequenceIndex_ : parts_[static_cast<size_t>(part)].sequence;
					const int rawIndex = SkinTexture(model, family, mesh.skinref);
					const QString name = QString::fromStdString(
						model.Textures()[static_cast<size_t>(rawIndex)].name);
					for (const TextureScroll &scroll : scrolls)
					{
						if (scroll.texIndex >= 0 ? scroll.texIndex != rawIndex
							: scroll.texName.compare(name, Qt::CaseInsensitive) != 0)
							continue;
						const auto other = scroll.sequences.find(sequence);
						gpu->scroll = other != scroll.sequences.end() ? other->second : scroll.speed;
						if (scroll.additive)
						{
							gpu->additive = true;
							gpu->alphaBlend = false;
						}
						break;
					}
				}
				if (part < 0 && !gpu->chrome && gpu->scroll.isNull())
				{
					for (const BodyPartScroll &scroll : effects_.scrolls)
					{
						if (scroll.bodyPart == bpIndex)
							gpu->scroll = QVector2D(scroll.u, scroll.v);
					}
				}
				if (hasTexture)
				{
					const auto &matTex = ownerModel->Textures()[static_cast<size_t>(texIndex)];
					gpu->fullbright = matTex.fullbright;
					gpu->twoSided = matTex.twoSided;
					if (matTex.paintHasNameState)
						gpu->depthWrite = matTex.paintDepthWrite;
					if (gpu->alphaBlend)
						gpu->alphaTest = (matTex.flags & 0x40) != 0;
					if (!gpu->chrome && matTex.envMapToken >= 0)
					{
						float addBright = 0.0f;
						if (const char *cubeName = EnvCubeNameForToken(matTex.envMapToken, addBright))
						{
							gpu->envCube = GetEnvCubeTexture(cubeName);
							gpu->envAddBright = addBright;
						}
					}
				}
				gpu->count = static_cast<GLsizei>(mesh.triangles.size() * 3);
				gpu->verts.reserve(static_cast<size_t>(gpu->count) * 8);
				for (const auto &tri : mesh.triangles)
				{
					const StudioModel::Vec3 *p[3] = { &tri.a, &tri.b, &tri.c };
					const StudioModel::Vec3 *n[3] = { &tri.na, &tri.nb, &tri.nc };
					const float s[3] = { tri.sa, tri.sb, tri.sc };
					const float t[3] = { tri.ta, tri.tb, tri.tc };
					for (int i = 0; i < 3; ++i)
					{
						gpu->verts.push_back(p[i]->x);
						gpu->verts.push_back(p[i]->y);
						gpu->verts.push_back(p[i]->z);
						gpu->verts.push_back(n[i]->x);
						gpu->verts.push_back(n[i]->y);
						gpu->verts.push_back(n[i]->z);
						gpu->verts.push_back(s[i] * uScale);
						gpu->verts.push_back(t[i] * vScale);
					}
				}

				gpu->vbo.create();
				gpu->vbo.bind();
				gpu->vbo.allocate(gpu->verts.data(),
					static_cast<int>(gpu->verts.size()) * sizeof(float));
				gpu->vao.create();
				gpu->vao.bind();
				const int posLoc = program_->attributeLocation("aPosition");
				const int normLoc = program_->attributeLocation("aNormal");
				const int uvLoc = program_->attributeLocation("aTexCoord");
				const int stride = 8 * sizeof(float);
				program_->enableAttributeArray(posLoc);
				program_->setAttributeBuffer(posLoc, GL_FLOAT, 0, 3, stride);
				program_->enableAttributeArray(normLoc);
				program_->setAttributeBuffer(normLoc, GL_FLOAT, 3 * sizeof(float), 3, stride);
				program_->enableAttributeArray(uvLoc);
				program_->setAttributeBuffer(uvLoc, GL_FLOAT, 6 * sizeof(float), 2, stride);
				gpu->vao.release();
				gpu->vbo.release();
				meshes_.push_back(std::move(gpu));
			}
		}
	}

	void ModelViewWidget::SetupMatrices(int width, int height)
	{
		const float aspect = height > 0 ? static_cast<float>(width) / height : 1.0f;

		const bool firstPerson = cameraMode_ == CameraMode::FirstPerson;
		const float baseFov = firstPerson ? firstPersonFov_ : 45.0f;

		// QMatrix4x4::perspective() takes a *vertical* FOV; the horizontal
		// FOV then falls out of aspect (width/height). If we always fed it
		// baseFov directly, a tall/narrow first-person viewport (aspect < 1)
		// would end up with a horizontal FOV *smaller* than baseFov,
		// clipping the sides of the view-model. To guarantee the configured
		// FOV is always satisfied horizontally in that case, we solve for
		// the vertical angle that keeps the *horizontal* angle pinned to
		// baseFov whenever the first-person viewport is taller than wide.
		//
		// This is deliberately based only on the window's aspect ratio, not
		// on the model's actual geometry: an earlier version tried to widen
		// the FOV further based on the mesh's real angular extent, but .mdl
		// view-models can contain secondary particle/glow-effect meshes
		// positioned far off to the side (not reliably distinguishable from
		// real geometry), which blew the computed FOV out into a fisheye
		// view and made the FOV field on the panel stop having any visible
		// effect. If a specific weapon still doesn't fully fit, widen the
		// FOV field manually.
		float verticalFov = baseFov;
		if (firstPerson && aspect < 1.0f)
		{
			const float horizontalHalfRad = qDegreesToRadians(baseFov * 0.5f);
			const float verticalHalfRad = std::atan(std::tan(horizontalHalfRad) / aspect);
			verticalFov = qRadiansToDegrees(verticalHalfRad) * 2.0f;
		}

		QMatrix4x4 projection;
		projection.perspective(verticalFov, aspect,
			firstPerson ? kFirstPersonNear : 0.1f, firstPerson ? 16777216.0f : 100000.0f);

		const float s = modelScale_;
		QMatrix4x4 model;
		// Studio models live in their native Z-up frame (Forward=+X, Up=+Z,
		// Right=+Y), exactly as HLAM's SetupPosition leaves them with default
		// zero angles. Do NOT rotate the model into Y-up space - HLAM orients
		// the camera instead, with default view direction +X and up +Z, so the
		// model's front faces the viewer without mirroring.
		model.scale(s);
		// Hand-view mirror (see SetModelMirrored): the engine mirrors view
		// models on Y when cl_righthand flips them.
		if (modelMirrored_)
			model.scale(1.0f, -1.0f, 1.0f);
		if (firstPerson)
			model.translate(0.0f, 0.0f, -1.0f);

		// Lighting normals come from the unmirrored model: hw.dll negates the
		// normal's Y only before lighting and mirrors the result, so a flipped
		// model keeps the lighting it had when stored.
		QMatrix4x4 modelNormals;
		modelNormals.scale(s);
		if (firstPerson)
			modelNormals.translate(0.0f, 0.0f, -1.0f);

		QMatrix4x4 flipZ;
		flipZ.scale(1.0f, 1.0f, -1.0f);

		if (firstPerson)
		{
			QMatrix4x4 view;
			view.lookAt(QVector3D(0, 0, 0), QVector3D(1, 0, 0), QVector3D(0, 0, 1));
			const QMatrix4x4 mvp = projection * view * model;
			bool invertible = false;
			const QMatrix4x4 viewModel = view * model;
			const QMatrix4x4 normalMatrix = view * modelNormals;
			const QMatrix4x4 invNormal = normalMatrix.inverted(&invertible);
			const QMatrix4x4 normalFinal = invNormal.transposed();
			const QMatrix4x4 envFinal = flipZ * invNormal;
			QMatrix4x4 lightRotation;
			lightRotation.rotate(lightPitch_, 1.0f, 0.0f, 0.0f);
			lightRotation.rotate(lightYaw_, 0.0f, 1.0f, 0.0f);
			mvp_ = mvp;
			viewModel_ = viewModel;
			program_->bind();
			program_->setUniformValue(mvpLoc_, mvp);
			program_->setUniformValue(normalMatrixLoc_, normalFinal);
			program_->setUniformValue(viewModelMatrixLoc_, viewModel);
			program_->setUniformValue(envMatrixLoc_, envFinal);
			program_->setUniformValue(lightDirLoc_, lightRotation.mapVector(QVector3D(0.4f, 0.6f, 1.0f)));
			program_->setUniformValue(fillLightDirLoc_, lightRotation.mapVector(QVector3D(-0.5f, -0.3f, 0.6f)));
			program_->setUniformValue(texLoc_, 0);
			program_->setUniformValue(envCubeLoc_, 1);
			program_->release();
			return;
		}

		const QVector3D centerModel(centerX_, centerY_, centerZ_);
		const QVector3D centerWorld = model.map(centerModel);

		// Orbit camera in the same Z-up frame as HLAM. pitch=yaw=0 looks along
		// -X at the model center with up=+Z, giving the front-facing default
		// view that matches HLAM's Camera (forward=+X, up=+Z).
		const float pitchRad = qDegreesToRadians(pitch_);
		const float yawRad = qDegreesToRadians(yaw_);
		const float cp = std::cos(pitchRad);
		QVector3D dirToCamera(
			cp * std::cos(yawRad), cp * std::sin(yawRad), std::sin(pitchRad));
		dirToCamera.normalize();

		const QVector3D eye = centerWorld + dirToCamera * distance_;

		QMatrix4x4 view;
		view.lookAt(eye, centerWorld, QVector3D(0, 0, 1));

		const QMatrix4x4 mvp = projection * view * model;
		bool invertible = false;
		const QMatrix4x4 viewModel = view * model;
		const QMatrix4x4 normalMatrix = view * modelNormals;
		const QMatrix4x4 invNormal = normalMatrix.inverted(&invertible);
		const QMatrix4x4 normalFinal = invNormal.transposed();
		const QMatrix4x4 envFinal = flipZ * invNormal;

		// Both lights are defined directly in view/camera space (not
		// transformed by the model or view matrices), so they stay fixed
		// relative to the camera as you orbit -- a "headlight" pair, one key
		// light from the upper right and a dimmer fill from the lower left.
		// lightYaw_/lightPitch_ let the user rotate both if a particular
		// model's own surface normals still end up poorly lit either way.
		QMatrix4x4 lightRotation;
		lightRotation.rotate(lightPitch_, 1.0f, 0.0f, 0.0f);
		lightRotation.rotate(lightYaw_, 0.0f, 1.0f, 0.0f);
		const QVector3D keyLight = lightRotation.mapVector(QVector3D(0.4f, 0.6f, 1.0f));
		const QVector3D fillLight = lightRotation.mapVector(QVector3D(-0.5f, -0.3f, 0.6f));

		mvp_ = mvp;
		viewModel_ = viewModel;
		program_->bind();
		program_->setUniformValue(mvpLoc_, mvp);
		program_->setUniformValue(normalMatrixLoc_, normalFinal);
		program_->setUniformValue(viewModelMatrixLoc_, viewModel);
		program_->setUniformValue(envMatrixLoc_, envFinal);
		program_->setUniformValue(lightDirLoc_, keyLight);
		program_->setUniformValue(fillLightDirLoc_, fillLight);
		program_->setUniformValue(texLoc_, 0);
		program_->setUniformValue(envCubeLoc_, 1);
		program_->release();
	}

	void ModelViewWidget::paintGL()
	{
		glClearColor(0.16f, 0.18f, 0.20f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		DrawScene(false);
	}

	void ModelViewWidget::DrawScene(bool capture)
	{
		// Resetting a potentially stuck state from Qt/driver
		glDisable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glDepthMask(GL_TRUE);

		if (!model_ || !program_)
			return;

		if (effectTexturesDirty_)
		{
			effectTextures_.clear();
			effectTexturesDirty_ = false;
		}
		if (!gpuBuilt_)
		{
			BuildGpuMeshes();
			gpuBuilt_ = true;
		}

		SetupMatrices(width(), height());

		program_->bind();
		program_->setUniformValue(alphaModeLoc_, capture ? 1.0f : 0.0f);
		program_->setUniformValue(alphaTestLoc_, 1.0f);
		program_->setUniformValue(useTexLoc_, wireframe_ ? 0.0f : 1.0f);
		program_->setUniformValue(colorLoc_, QVector4D(0.7f, 0.7f, 0.7f, 1.0f));
		program_->setUniformValue(unlitLoc_, 0.0f);

		if (wireframe_)
		{
			glDisable(GL_CULL_FACE);
			glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
		}

		const auto bindMeshTexture = [&](const std::unique_ptr<GpuMesh> &gpu)
		{
			program_->setUniformValue(chromeLoc_, gpu->chrome ? 1.0f : 0.0f);
			const bool useEnv = !wireframe_ && gpu->envCube != 0;
			program_->setUniformValue(useEnvLoc_, useEnv ? 1.0f : 0.0f);
			program_->setUniformValue(envAddBrightLoc_, gpu->envAddBright);
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_CUBE_MAP, useEnv ? gpu->envCube : 0);
			glActiveTexture(GL_TEXTURE0);
			const auto &textures = gpu->part < 0
				? textures_ : parts_[static_cast<size_t>(gpu->part)].textures;
			const GLuint boundTexture = CurrentBoundSpriteTexture(gpu->part, gpu->texture);
			if (boundTexture != 0)
				glBindTexture(GL_TEXTURE_2D, boundTexture);
			else if (gpu->texture >= 0 && gpu->texture < static_cast<int>(textures.size()) && !wireframe_)
				textures[static_cast<size_t>(gpu->texture)]->bind(0);
			else if (!textures.empty())
				textures[0]->bind(0);
		};

		const auto drawGpuMesh = [&](const std::unique_ptr<GpuMesh> &gpu)
		{
			// A mirrored model is drawn without face culling, as the engine does
			// for a flipped view model (some pak archive models mix reversed and
			// normal triangle winding in one model).
			const bool twoSided = (gpu->twoSided || modelMirrored_) && !wireframe_;
			if (twoSided)
				glDisable(GL_CULL_FACE);
			// The game restarts a flowing texture's offset every second.
			const bool scrolled = !gpu->scroll.isNull() && !wireframe_;
			if (scrolled)
			{
				const float seconds = ClockSeconds();
				program_->setUniformValue(uvOffsetLoc_, gpu->scroll * (seconds - std::floor(seconds)));
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
			}
			gpu->vao.bind();
			glDrawArrays(GL_TRIANGLES, 0, gpu->count);
			gpu->vao.release();
			if (scrolled)
			{
				program_->setUniformValue(uvOffsetLoc_, QVector2D());
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			}
			if (twoSided)
				glEnable(GL_CULL_FACE);
		};

		// Opaque pass: everything except additive-flagged (glow/particle FX)
		// and alpha-blended weapon paint meshes, drawn normally. In wireframe
		// mode all meshes are just included here -- there's nothing to blend,
		// it's all outlines.
		bool hasAdditive = false;
		bool hasAlphaBlend = false;
		for (const auto &gpu : meshes_)
		{
			if (!wireframe_ && gpu->additive)
			{
				hasAdditive = true;
				continue;
			}
			if (!wireframe_ && gpu->alphaBlend)
			{
				hasAlphaBlend = true;
				continue;
			}

			bindMeshTexture(gpu);
			program_->setUniformValue(unlitLoc_, gpu->fullbright ? 1.0f : 0.0f);
			drawGpuMesh(gpu);
		}

		// Translucent pass: weapon paints whose file name has a "$...a" state
		// (e.g. painttranslucent_$0a_m134w_v.tga). The reference engine alpha-
		// blends them with the image's own TGA alpha, unlit and two-sided,
		// without alpha-testing unmasked textures and without writing depth.
		if (hasAlphaBlend)
		{
			glEnable(GL_BLEND);
			if (capture)
			{
				// Into a transparent buffer, keep premultiplied colour and
				// true coverage alpha; GrabTransparentImage un-premultiplies.
				glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
					GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
				program_->setUniformValue(alphaModeLoc_, 0.0f);
			}
			else
			{
				// On screen the widget framebuffer stays opaque: blend the
				// colour with the texture alpha but leave the destination
				// alpha at the 1 paintGL cleared it to, so the coverage of
				// the blended paint does not accumulate in the alpha channel
				// (grabFramebuffer() would then return premultiplied colour).
				glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
					GL_ZERO, GL_ONE);
			}

			for (const auto &gpu : meshes_)
			{
				if (wireframe_ || !gpu->alphaBlend || gpu->additive)
					continue;

				glDepthMask(gpu->depthWrite ? GL_TRUE : GL_FALSE);
				bindMeshTexture(gpu);
				program_->setUniformValue(unlitLoc_, gpu->fullbright ? 1.0f : 0.0f);
				program_->setUniformValue(alphaTestLoc_, gpu->alphaTest ? 1.0f : 0.0f);
				drawGpuMesh(gpu);
			}

			program_->setUniformValue(alphaTestLoc_, 1.0f);
			program_->setUniformValue(unlitLoc_, 0.0f);
			program_->setUniformValue(alphaModeLoc_, capture ? 1.0f : 0.0f);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			glDepthMask(GL_TRUE);
			glDisable(GL_BLEND);
		}

		// Additive pass: STUDIO_NF_ADDITIVE textures (fire, glow, particle FX)
		// represent self-illumination that's meant to blend into whatever is
		// behind it, not an opaque surface -- draw them blended (GL_ONE so
		// they add light rather than being alpha-composited), unlit (see the
		// shader), and without writing depth so they layer like light instead
		// of occluding/z-fighting with geometry behind them.
		if (hasAdditive)
		{
			glEnable(GL_BLEND);
			glDepthMask(GL_FALSE);
			program_->setUniformValue(unlitLoc_, 1.0f);
			if (capture)
			{
				// Into a transparent buffer: add the light to the colour like
				// on screen, but keep the brightest alpha instead of summing it,
				// so overlapping glows can't push alpha past what they emit.
				glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
				glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
				program_->setUniformValue(alphaModeLoc_, 2.0f);
			}
			else
			{
				glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			}

			for (const auto &gpu : meshes_)
			{
				if (!gpu->additive)
					continue;

				bindMeshTexture(gpu);
				drawGpuMesh(gpu);
			}

			program_->setUniformValue(unlitLoc_, 0.0f);
			program_->setUniformValue(alphaModeLoc_, capture ? 1.0f : 0.0f);
			if (capture)
			{
				glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
				glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			}
			glDepthMask(GL_TRUE);
			glDisable(GL_BLEND);
		}

		if (wireframe_)
		{
			glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
			glEnable(GL_CULL_FACE);
		}

		program_->release();

		DrawSprites(capture);
	}

	QImage ModelViewWidget::GrabTransparentImage()
	{
		if (!model_ || !program_ || !isValid())
			return QImage();

		const qreal dpr = devicePixelRatioF();
		const QSize size(std::max(1, qRound(width() * dpr)),
			std::max(1, qRound(height() * dpr)));

		makeCurrent();

		QImage result;
		{
			// Render into our own FBO instead of the widget's: its alpha is
			// composited against the window, so it can't carry transparency.
			// 4x MSAA (resolved below) gives smooth edges on the cut-out.
			QOpenGLFramebufferObjectFormat format;
			format.setAttachment(QOpenGLFramebufferObject::CombinedDepthStencil);
			format.setInternalTextureFormat(GL_RGBA8);
			QOpenGLFramebufferObjectFormat msaaFormat = format;
			msaaFormat.setSamples(4);

			auto renderFbo = std::make_unique<QOpenGLFramebufferObject>(size, msaaFormat);
			if (!renderFbo->isValid())
				renderFbo = std::make_unique<QOpenGLFramebufferObject>(size, format); // No MSAA support.
			QOpenGLFramebufferObject resolveFbo(size, format);

			if (renderFbo->isValid() && resolveFbo.isValid())
			{
				if (!gpuBuilt_)
				{
					BuildGpuMeshes();
					gpuBuilt_ = true;
				}

				renderFbo->bind();
				glViewport(0, 0, size.width(), size.height());
				glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				DrawScene(true);

				// Resolve MSAA (a plain blit also works when it isn't multisampled).
				QOpenGLFramebufferObject::blitFramebuffer(&resolveFbo, renderFbo.get(),
					GL_COLOR_BUFFER_BIT, GL_NEAREST);

				resolveFbo.bind();
				std::vector<uchar> pixels(static_cast<size_t>(size.width()) * size.height() * 4);
				glPixelStorei(GL_PACK_ALIGNMENT, 1);
				glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

				// The buffer holds premultiplied colour (opaque pixels have alpha
				// 1; glows add light and the brightest-channel alpha). Convert to
				// straight alpha for PNG, flipping from GL's bottom-up rows.
				// Alpha is raised to the brightest colour channel first, so
				// overlapping glows (colour summed, alpha maxed) can't overflow.
				result = QImage(size, QImage::Format_RGBA8888);
				for (int y = 0; y < size.height(); ++y)
				{
					const uchar *src = pixels.data()
						+ static_cast<size_t>(size.height() - 1 - y) * size.width() * 4;
					uchar *dst = result.scanLine(y);
					for (int x = 0; x < size.width(); ++x, src += 4, dst += 4)
					{
						const int a = std::max({ static_cast<int>(src[3]),
							static_cast<int>(src[0]), static_cast<int>(src[1]),
							static_cast<int>(src[2]) });
						if (a == 0)
						{
							dst[0] = dst[1] = dst[2] = dst[3] = 0;
							continue;
						}
						dst[0] = static_cast<uchar>(std::min(255, (src[0] * 255 + a / 2) / a));
						dst[1] = static_cast<uchar>(std::min(255, (src[1] * 255 + a / 2) / a));
						dst[2] = static_cast<uchar>(std::min(255, (src[2] * 255 + a / 2) / a));
						dst[3] = static_cast<uchar>(a);
					}
				}
				result.setDevicePixelRatio(1.0);

				resolveFbo.release();
			}
		}

		// Hand the context back in the state paintGL expects.
		glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
		glViewport(0, 0, qRound(width() * dpr), qRound(height() * dpr));
		doneCurrent();
		update();
		return result;
	}

	void ModelViewWidget::resizeGL(int w, int h)
	{
		glViewport(0, 0, w, h);
	}

	void ModelViewWidget::mousePressEvent(QMouseEvent *event)
	{
		if (cameraMode_ == CameraMode::FirstPerson)
			LeaveFirstPerson();
		if (event->button() == Qt::LeftButton)
		{
			lastMouse_ = event->pos();
			dragging_ = true;
		}
		else if (event->button() == Qt::RightButton)
		{
			lastMouse_ = event->pos();
			panning_ = true;
		}
	}

	void ModelViewWidget::mouseMoveEvent(QMouseEvent *event)
	{
		const QPoint delta = event->pos() - lastMouse_;
		lastMouse_ = event->pos();

		if (dragging_)
		{
			// Horizontal matches HLAM feel (_yaw -= dx). Vertical is flipped so a
			// downward drag (Qt delta.y > 0) tilts the model forward.
			yaw_ -= delta.x() * 0.5f;
			pitch_ += delta.y() * 0.5f;
			pitch_ = std::clamp(pitch_, -89.0f, 89.0f);
			update();
		}
		else if (panning_)
		{
			// Pan by moving the orbit pivot itself, using the camera's
			// *current* right/up basis (recomputed from yaw_/pitch_, not
			// just valid at the default angle) -- not a separate, decoupled
			// view-space offset. That old approach only matched "pan in
			// screen space" at yaw=pitch=0; at any other orbit angle it
			// translated the scene along the wrong (world, not camera) axes,
			// and since it never moved the actual pivot, orbiting afterward
			// (left-drag) would swing the view right back away from wherever
			// panning had put things on screen. Moving the pivot directly
			// fixes both: pan tracks the mouse at any angle, and subsequent
			// orbiting continues around wherever you just panned to.
			const float pitchRad = qDegreesToRadians(pitch_);
			const float yawRad = qDegreesToRadians(yaw_);
			const float cp = std::cos(pitchRad);
			QVector3D dirToCamera(cp * std::cos(yawRad), cp * std::sin(yawRad), std::sin(pitchRad));
			dirToCamera.normalize();
			const QVector3D forward = -dirToCamera;
			const QVector3D worldUp(0.0f, 0.0f, 1.0f);
			QVector3D right = QVector3D::crossProduct(forward, worldUp);
			if (right.lengthSquared() < 1e-8f) // Looking straight up/down: worldUp is degenerate, pick any right.
				right = QVector3D(0.0f, 1.0f, 0.0f);
			right.normalize();
			const QVector3D camUp = QVector3D::crossProduct(right, forward).normalized();

			// Scale by distance so the drag-to-motion feel stays consistent
			// whether zoomed in close or looking at the whole scene.
			const float scale = distance_ * 0.0016f;
			const QVector3D offset = -right * (delta.x() * scale) + camUp * (delta.y() * scale);
			centerX_ += offset.x();
			// The pivot is stored in model space; a mirrored model flips Y
			// when mapped to world space, so undo that for the drag offset.
			centerY_ += modelMirrored_ ? -offset.y() : offset.y();
			centerZ_ += offset.z();
			update();
		}
	}

	void ModelViewWidget::mouseReleaseEvent(QMouseEvent *event)
	{
		if (event->button() == Qt::LeftButton)
			dragging_ = false;
		else if (event->button() == Qt::RightButton)
			panning_ = false;
	}

	void ModelViewWidget::wheelEvent(QWheelEvent *event)
	{
		if (cameraMode_ == CameraMode::FirstPerson)
		{
			LeaveFirstPerson();
		}
		const int delta = event->angleDelta().y();
		distance_ *= (delta > 0) ? 0.9f : 1.1f;
		// The minimum used to be radius_*0.5 -- fine for a single compact
		// model, but radius_ is the bounding radius of *everything* in the
		// file. For a model with far-apart pieces (e.g. a boss standing
		// well away from its own attack-effect meshes), that alone could
		// keep you from ever zooming in close on just one part. Scale the
		// floor down a lot instead, with a small absolute minimum so it's
		// never degenerate.
		const float minDistance = std::max(radius_ * 0.02f, 0.5f);
		distance_ = std::clamp(distance_, minDistance, radius_ * 20.0f);
		update();
	}
}
