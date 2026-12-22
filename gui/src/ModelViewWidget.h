#pragma once

#include <QElapsedTimer>
#include <QOpenGLBuffer>
#include <QImage>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QSize>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "StudioModel.h"

class QMouseEvent;
class QTimer;
class QWheelEvent;

namespace cso_gui
{
	// Interactive 3D preview for studiomdl (.mdl) models.
	// Renders the parsed triangles with textures and simple diffuse lighting,
	// supports bodypart / skin selection, mouse orbit and wheel zoom.
	class ModelViewWidget final : public QOpenGLWidget, protected QOpenGLFunctions
	{
		Q_OBJECT

	public:
		explicit ModelViewWidget(QWidget *parent = nullptr);
		~ModelViewWidget() override;

		// Set the model to display. Clears the view if model is null.
		void SetModel(std::shared_ptr<StudioModel> model);
		void SetModel(std::shared_ptr<StudioModel> model, bool firstPerson);
		// Draws the model horizontally mirrored on its Y axis (the engine's
		// cl_righthand view-model flip), with backface culling off and the
		// lighting normals of the unmirrored model, as hw.dll/cso-cpp-hlmv2
		// do for mirrored view models. Cleared by SetModel().
		void SetModelMirrored(bool mirrored);
		bool ModelMirrored() const { return modelMirrored_; }
		void Clear();

		enum class CameraMode
		{
			Orbit,
			FirstPerson
		};

		void SetCameraMode(CameraMode mode);
		CameraMode GetCameraMode() const { return cameraMode_; }
		void SetFirstPersonFieldOfView(float fov);
		float FirstPersonFieldOfView() const { return firstPersonFov_; }

	signals:
		void CameraModeChanged(int mode);
		void FirstPersonFieldOfViewChanged(float fov);

	public:
		// Rebuilds the GPU textures from the model's current StudioModel::Texture
		// images on the next paint. Needed after swapping in an externally
		// resolved texture (SetTextureImage), since BuildGpuMeshes only
		// uploads to the GPU once per SetModel() call otherwise.
		void ReloadTextures();

		// Loads a game file (e.g. "gfx/env/cx3rt.tga") for environment-map cube
		// faces. Supplied by the archive owner; without it env maps are skipped.
		void SetEnvImageLoader(std::function<QImage(const QString &)> loader);

		// Model JSON "bindSpr": a sprite frame replaces a texture's image for
		// matching model sequences and frames (see CStudioModelConfig
		// GetBoundSpriteTextureId in cso-cpp-hlmv2). Blending/material state
		// still comes from the model texture.
		struct BoundSpriteSequence
		{
			int index = -1;
			bool isLoop = false;
			bool isSyncFrame = false;
			int offsetFrame = 0;
			int startFrame = 0;
			int endFrame = 0;
			float frameRate = 1.0f;
		};

		struct BoundSprite
		{
			int texIndex = -1;
			float sprFps = 30.0f;
			std::vector<QImage> frames;
			std::vector<BoundSpriteSequence> sequences;
		};

		// Replaces the bound-sprite list (cleared on SetModel). The widget
		// owns a small timer that repaints while a time-driven sprite frame
		// changes; sync frames follow the model sequence/frame instead.
		void SetBoundSprites(std::vector<BoundSprite> sprites);

		// Texture indices currently replaced by a weapon paint or character
		// hand image: those ignore bindSpr, like hw.dll's StudioSetupSkin.
		void SetReskinnedTextureIndices(std::vector<int> indices);

		// Game-applied hand textures can carry a different coordinate size
		// than the texture they replace (hw.dll's hand table: a texture whose
		// height matches the record uses the record's width/height instead).
		// Overrides are keyed by raw texture index and cleared on SetModel.
		void SetTextureUvOverride(int index, int width, int height);
		void ClearTextureUvOverrides();

		// Bodyparts are bodygroups: the full model is composed of one submodel
		// chosen from each bodypart, all rendered together.
		int BodyPartCount() const;
		int SubModelCount(int bodyPart) const;
		int CurrentBodyPart() const;
		int CurrentSubModel(int bodyPart) const;
		void SetBodyPart(int index);       // bodypart whose group is edited
		void SetSubModel(int bodyPart, int subModel);

		int SkinFamilyCount() const;
		int CurrentSkinFamily() const;
		void SetSkinFamily(int index);

		bool Wireframe() const { return wireframe_; }
		void SetWireframe(bool enabled);

		// Recomputes the pivot/radius/distance fresh from the model's own
		// geometry and restores the default orbit angle, discarding any
		// pan/orbit/zoom drift from this viewing session. Useful after
		// panning gets a multi-piece model's camera lost (see the pan
		// comment in mouseMoveEvent for why that could happen).
		void ResetView();

		// Where a texture's additive-render decision came from.
		enum class AdditiveSource
		{
			None,           // Not additive.
			Flag,           // STUDIO_NF_ADDITIVE is set in the file.
			NamePrefix,     // Name starts with "$0a_"/"$0b_" (see AdditiveSourceFor).
			PaintState,     // Weapon-paint file name has an additive "$" state.
			ManualOverride, // User explicitly toggled it, either way.
		};

		// Effective additive-render state for this texture right now: the
		// file's own STUDIO_NF_ADDITIVE flag, or an empirically observed CSO
		// naming convention (texture names starting with "$0a_"/"$0b_" are
		// consistently black-background effect textures across many models,
		// even when not flagged additive), or a manual override -- whichever
		// applies, with manual override always taking precedence.
		bool IsTextureAdditive(int textureIndex) const;
		AdditiveSource AdditiveSourceFor(int textureIndex) const;
		// Weapon-paint "$...a" state: alpha-blended translucent pass
		// (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, soft alpha kept).
		bool IsTextureAlphaBlend(int textureIndex) const;

		// Sets an explicit per-texture override (either direction), taking
		// precedence over the flag/name-based automatic detection above.
		// Cleared on the next SetModel() -- texture indices aren't
		// comparable across different files.
		void SetTextureForceAdditive(int textureIndex, bool force);
		bool HasManualAdditiveOverride(int textureIndex) const;

		// Rotates the (camera-attached) key + fill lights by these angles,
		// on top of their default direction. (0, 0) is the original look.
		void SetLightAngles(float yawDegrees, float pitchDegrees);
		float LightYaw() const { return lightYaw_; }
		float LightPitch() const { return lightPitch_; }

		int SequenceCount() const;
		const std::string &SequenceLabel(int index);
		void SetSequence(int index);
		int CurrentSequence() const { return sequenceIndex_; }
		int CurrentSequenceFrames() const;
		void SetSequenceFrame(float frame); // fractional frame index (0-based)
		float CurrentSequenceFrame() const { return sequenceFrame_; }
		void ApplyPose();                    // re-skin + rebuild current pose

		// Compute the model bounds. Returns false when no geometry exists.
		bool ModelBounds(float &minX, float &minY, float &minZ,
			float &maxX, float &maxY, float &maxZ) const;

		// Renders the model exactly as currently shown (same camera, pose, skin,
		// bodygroups, lighting, wireframe) into an offscreen buffer with a fully
		// transparent background -- only the model itself, no grey backdrop.
		// Antialiased (MSAA when available); the result is a straight-alpha
		// QImage::Format_RGBA8888 of the widget's size in device pixels, ready
		// for PNG. Additive/glow meshes become partially transparent light, so
		// they stay correct over any background. Returns a null image when no
		// model is loaded or rendering failed.
		QImage GrabTransparentImage();

	protected:
		void initializeGL() override;
		void paintGL() override;
		void resizeGL(int w, int h) override;
		void mousePressEvent(QMouseEvent *event) override;
		void mouseMoveEvent(QMouseEvent *event) override;
		void mouseReleaseEvent(QMouseEvent *event) override;
		void wheelEvent(QWheelEvent *event) override;

	private:
		struct GpuMesh
		{
			std::vector<float> verts;  // x,y,z,nx,ny,nz,u,v
			int texture = -1;
			bool chrome = false;       // STUDIO_NF_CHROME: env-mapped UVs
			bool additive = false;     // STUDIO_NF_ADDITIVE texture (glow/particle FX)
			bool alphaBlend = false;   // weapon paint "$...a": alpha-blended translucent pass
			bool depthWrite = true;    // paint "$" state bit 1 (false for "$0a"/"$0b")
			bool alphaTest = true;     // discard texels below 0.5 alpha (masked/opaque)
			bool fullbright = false;   // "$" name: unlit, drawn at texture brightness
			bool twoSided = false;     // "$" name with the cull bit clear
			GLuint envCube = 0;        // "@NNN" environment-map cube texture
			float envAddBright = 0.0f;
			QOpenGLVertexArrayObject vao;
			QOpenGLBuffer vbo;
			GLsizei count = 0;
		};

		void BuildGpuMeshes();
		// Draws the model into the currently bound framebuffer (no clear).
		// capture = true writes an alpha channel suited to a transparent
		// screenshot (see GrabTransparentImage); false is the normal on-screen
		// look.
		void DrawScene(bool capture);
		void SetupMatrices(int width, int height);
		void ComputeBounds(bool resetDistance);
		void LeaveFirstPerson();
		GLuint GetEnvCubeTexture(const std::string &cubeName);

		// bindSpr support.
		int ResolveBoundSpriteFrame(const BoundSprite &sprite, int sequence,
			float modelFrame, float currentTime) const;
		GLuint CurrentBoundSpriteTexture(int texIndex) const;
		bool HasTimeDrivenBoundSprite() const;
		void UpdateBoundSpriteTimer();
		void OnBoundSpriteTick();

		std::shared_ptr<StudioModel> model_;

		std::vector<std::unique_ptr<QOpenGLTexture>> textures_;
		std::vector<BoundSprite> boundSprites_;
		std::vector<std::vector<std::unique_ptr<QOpenGLTexture>>> boundSpriteTextures_;
		bool boundSpriteTexturesDirty_ = false;
		std::set<int> reskinnedTextureIndices_;
		QElapsedTimer boundSpriteClock_;
		QTimer *boundSpriteTimer_ = nullptr;
		std::vector<int> lastBoundSpriteFrames_;
		std::function<QImage(const QString &)> envImageLoader_;
		std::map<std::string, GLuint> envCubeTextures_;  // cube name -> GL texture
		// Per-texture UV coordinate size override, see SetTextureUvOverride.
		std::vector<QSize> uvOverride_;
		std::vector<std::unique_ptr<GpuMesh>> meshes_;
		std::vector<int> meshSkin_;  // skin family selected per mesh
		bool gpuBuilt_ = false;
		// Manual per-texture additive override, see SetTextureForceAdditive.
		// Present in the map = explicitly set by the user; value = forced state.
		std::map<int, bool> additiveOverrides_;

		std::unique_ptr<QOpenGLShaderProgram> program_;
		int mvpLoc_ = -1;
		int normalMatrixLoc_ = -1;
		int viewModelMatrixLoc_ = -1;
		int envMatrixLoc_ = -1;
		int useEnvLoc_ = -1;
		int envCubeLoc_ = -1;
		int envAddBrightLoc_ = -1;
		int lightDirLoc_ = -1;
		int fillLightDirLoc_ = -1;
		int unlitLoc_ = -1;
		int texLoc_ = -1;
		int useTexLoc_ = -1;
		int chromeLoc_ = -1;
		int colorLoc_ = -1;
		int alphaModeLoc_ = -1;
		int alphaTestLoc_ = -1;

		std::vector<int> bodyGroup_; // selected submodel per bodypart
		int activeBodyPart_ = 0;      // bodypart whose group is being edited
		int skinFamily_ = 0;
		int sequenceIndex_ = -1;      // -1 = rest pose
		float sequenceFrame_ = 0.0f;
		bool wireframe_ = false;
		float lightYaw_ = 0.0f;
		float lightPitch_ = 0.0f;

		float yaw_ = 0.0f;
		float pitch_ = 20.0f;
		float distance_ = 120.0f;
		float modelScale_ = 1.0f;
		CameraMode cameraMode_ = CameraMode::Orbit;
		bool firstPersonModel_ = false;
		bool modelMirrored_ = false;
		float firstPersonFov_ = 74.0f;
		QPoint lastMouse_;
		bool dragging_ = false;
		bool panning_ = false;

		float centerX_ = 0.0f, centerY_ = 0.0f, centerZ_ = 0.0f;
		float radius_ = 60.0f;
	};
}
