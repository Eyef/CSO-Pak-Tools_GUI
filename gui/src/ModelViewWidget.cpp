#include "ModelViewWidget.h"

#include <QMatrix4x4>
#include <QMouseEvent>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QTimer>
#include <QWheelEvent>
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
		base = texture(uTexture, uChrome > 0.5 ? n.xy * 0.5 + 0.5 : vTexCoord);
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
		if (!envCubeTextures_.empty() && context() && isValid())
		{
			makeCurrent();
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

	void ModelViewWidget::SetReskinnedTextureIndices(std::vector<int> indices)
	{
		reskinnedTextureIndices_.clear();
		for (const int index : indices)
			reskinnedTextureIndices_.insert(index);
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

		// Mirrors CStudioModelConfig::GetBoundSpriteTextureId in
		// cso-cpp-hlmv2 (and the engine's sprite tick): without endFrame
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

	GLuint ModelViewWidget::CurrentBoundSpriteTexture(int texIndex) const
	{
		if (texIndex < 0 || reskinnedTextureIndices_.count(texIndex) != 0 ||
			boundSpriteTextures_.size() != boundSprites_.size() ||
			boundSpriteTexturesDirty_)
			return 0;

		const float currentTime = boundSpriteClock_.isValid()
			? static_cast<float>(boundSpriteClock_.elapsed()) / 1000.0f : 0.0f;
		for (size_t i = 0; i < boundSprites_.size(); ++i)
		{
			const BoundSprite &sprite = boundSprites_[i];
			if (sprite.texIndex != texIndex || sprite.frames.empty())
				continue;
			const int frame = ResolveBoundSpriteFrame(sprite, sequenceIndex_,
				sequenceIndex_ < 0 ? 0.0f : sequenceFrame_, currentTime);
			if (frame < 0)
				continue;
			if (i < boundSpriteTextures_.size() &&
				frame < static_cast<int>(boundSpriteTextures_[i].size()) &&
				boundSpriteTextures_[i][static_cast<size_t>(frame)])
				return boundSpriteTextures_[i][static_cast<size_t>(frame)]->textureId();
			return 0;
		}
		return 0;
	}

	bool ModelViewWidget::HasTimeDrivenBoundSprite() const
	{
		if (!model_ || boundSprites_.empty())
			return false;
		for (const auto &sprite : boundSprites_)
		{
			if (sprite.frames.empty() || reskinnedTextureIndices_.count(sprite.texIndex) != 0)
				continue;
			for (const auto &seq : sprite.sequences)
			{
				if (seq.index == sequenceIndex_ && !seq.isSyncFrame)
					return true;
			}
		}
		return false;
	}

	void ModelViewWidget::UpdateBoundSpriteTimer()
	{
		if (!boundSpriteTimer_)
			return;
		lastBoundSpriteFrames_.clear();
		if (HasTimeDrivenBoundSprite())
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
		if (!model_ || !HasTimeDrivenBoundSprite())
		{
			UpdateBoundSpriteTimer();
			return;
		}
		const float currentTime = boundSpriteClock_.isValid()
			? static_cast<float>(boundSpriteClock_.elapsed()) / 1000.0f : 0.0f;
		std::vector<int> frames;
		frames.reserve(boundSprites_.size());
		for (const auto &sprite : boundSprites_)
		{
			if (reskinnedTextureIndices_.count(sprite.texIndex) != 0)
			{
				frames.push_back(-2);
				continue;
			}
			frames.push_back(ResolveBoundSpriteFrame(sprite, sequenceIndex_,
				sequenceIndex_ < 0 ? 0.0f : sequenceFrame_, currentTime));
		}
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

		const auto &tex = model_->Textures()[static_cast<size_t>(textureIndex)];
		// A weapon paint whose file name has a "$" state replaces the whole
		// model-texture name state (CStudioModelRenderer::ResolveMeshMaterialState).
		if (tex.paintHasNameState)
		{
			if (tex.paintBlend == StudioModel::TextureBlendMode::Additive ||
				tex.paintBlend == StudioModel::TextureBlendMode::AdditiveAlpha)
				return AdditiveSource::PaintState;
			return AdditiveSource::None;
		}
		if ((tex.flags & 0x20) != 0)
			return AdditiveSource::Flag;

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
			return AdditiveSource::NamePrefix;

		return AdditiveSource::None;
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
			if (gpu->texture == textureIndex)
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
		sequenceIndex_ = index;
		sequenceFrame_ = 0.0f;
		UpdateBoundSpriteTimer();
		// Sequences' blended rest-frame faces +X, so look from the +X side;
		// the raw rest reference pose faces -Y instead, so orbit back there.
		yaw_ = (index < 0) ? -90.0f : 0.0f;
		ApplyPose();
		// Establish the pivot once for the newly selected sequence. Do not do
		// this for every frame: root motion and pose bounds would move the camera.
		ComputeBounds(false);
	}

	void ModelViewWidget::SetSequenceFrame(float frame)
	{
		const int frames = CurrentSequenceFrames();
		if (frames > 0)
			frame = std::clamp(frame, 0.0f, static_cast<float>(frames - 1));
		if (frame < 0)
			frame = 0;
		if (std::abs(sequenceFrame_ - frame) < 0.0001f)
			return;
		sequenceFrame_ = frame;
		ApplyPose();
	}

	void ModelViewWidget::ApplyPose()
	{
		if (!model_)
			return;
		// Re-skin the model into the requested sequence pose.
		model_->ApplyFrame(sequenceIndex_,
			sequenceIndex_ < 0 ? 0.0f : static_cast<float>(sequenceFrame_));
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
		for (const auto &bp : model_->BodyParts())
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
	}

	void ModelViewWidget::BuildGpuMeshes()
	{
		meshes_.clear();
		textures_.clear();
		if (!model_ || !program_)
			return;

		const int bpCount = BodyPartCount();
		if (bpCount == 0)
			return;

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

		// skin family -> texture index mapping.
		const int numSkins = SkinFamilyCount();
		const auto &skinRefs = model_->SkinRefs();
		const int perFamily = skinRefs.empty()
			? 0 : static_cast<int>(skinRefs.size()) / std::max(numSkins, 1);
		auto skinToTex = [&](int skinref) -> int
		{
			if (numSkins <= 0 || perFamily <= 0)
				return skinref;
			const int family = std::clamp(skinFamily_, 0, numSkins - 1);
			const int idx = family * perFamily + skinref;
			if (idx < 0 || idx >= static_cast<int>(skinRefs.size()))
				return -1;
			const int ref = skinRefs[static_cast<size_t>(idx)];
			if (ref < 0 || ref >= static_cast<int>(model_->Textures().size()))
				return -1;
			return ref;
		};

		// Render all bodyparts together (bodygroups), each picking the submodel
		// selected in bodyGroup_. This composes the complete model.
		for (int bpIndex = 0; bpIndex < bpCount; ++bpIndex)
		{
			const auto &bp = model_->BodyParts()[static_cast<size_t>(bpIndex)];
			int subIndex = 0;
			if (bpIndex < static_cast<int>(bodyGroup_.size()))
				subIndex = bodyGroup_[static_cast<size_t>(bpIndex)];
			if (subIndex < 0 || subIndex >= static_cast<int>(bp.models.size()))
				continue;
			const auto &sub = bp.models[static_cast<size_t>(subIndex)];
			for (const auto &mesh : sub.meshes)
			{
				if (mesh.triangles.empty())
					continue;
				const int texIndex = skinToTex(mesh.skinref);
				// Normalize texel UVs by the resolved texture's width/height
				// (version 2026 meshes already carry 0..1 coordinates).
				float uScale = 1.0f, vScale = 1.0f;
				if (texIndex >= 0 && texIndex < static_cast<int>(model_->Textures().size()))
				{
					const StudioModel::Texture &source = model_->Textures()[static_cast<size_t>(texIndex)];
					if (texIndex < static_cast<int>(uvOverride_.size()) &&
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
				auto gpu = std::make_unique<GpuMesh>();
				gpu->texture = texIndex;
				gpu->additive = IsTextureAdditive(texIndex);
				gpu->alphaBlend = !gpu->additive && IsTextureAlphaBlend(texIndex);
				gpu->chrome = texIndex >= 0 &&
					texIndex < static_cast<int>(model_->Textures().size()) &&
					(model_->Textures()[static_cast<size_t>(texIndex)].flags & 0x02) != 0;
				if (texIndex >= 0 && texIndex < static_cast<int>(model_->Textures().size()))
				{
					const auto &matTex = model_->Textures()[static_cast<size_t>(texIndex)];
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
			const GLuint boundTexture = CurrentBoundSpriteTexture(gpu->texture);
			if (boundTexture != 0)
				glBindTexture(GL_TEXTURE_2D, boundTexture);
			else if (gpu->texture >= 0 && gpu->texture < static_cast<int>(textures_.size()) && !wireframe_)
				textures_[static_cast<size_t>(gpu->texture)]->bind(0);
			else if (!textures_.empty())
				textures_[0]->bind(0);
		};

		const auto drawGpuMesh = [&](const std::unique_ptr<GpuMesh> &gpu)
		{
			// A mirrored model is drawn without face culling, as the engine does
			// for a flipped view model (some pak archive models mix reversed and
			// normal triangle winding in one model).
			const bool twoSided = (gpu->twoSided || modelMirrored_) && !wireframe_;
			if (twoSided)
				glDisable(GL_CULL_FACE);
			gpu->vao.bind();
			glDrawArrays(GL_TRIANGLES, 0, gpu->count);
			gpu->vao.release();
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
