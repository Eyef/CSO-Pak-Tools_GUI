#pragma once

#include <functional>
#include <memory>
#include <vector>

#include <QImage>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include "SpriteImage.h"
#include "StudioModel.h"

// Sprites and extra models the game shows with a .mdl but that the .mdl does
// not contain by itself:
//
//  * studio events of a sequence, in the .mdl or in a .seq file: "#I469 S0.16
//    ..." effect options and the numeric GoldSource muzzle flash options. Both
//    draw sprites/muzzleflash<N>.spr at an attachment.
//  * per-weapon data that lives in the game's client.dll, not in any game
//    file: second models drawn over a view model (v_linkattacksg_parts.mdl) and
//    sprites a weapon keeps on its attachments during a sequence. It is shipped
//    as a resource (gui/resources/cso_weapon_data.json).
namespace cso_gui
{
	// A sprite ready to be drawn in the 3D view.
	struct EffectSprite
	{
		struct Frame
		{
			QImage image;
			// Position of the quad's left and top edge relative to the point
			// the sprite is drawn at, in sprite pixels (Y up).
			float left = 0.0f;
			float up = 0.0f;
		};

		std::vector<Frame> frames;
		// v2 additive sprites get a synthesised alpha in SpriteImage; the
		// additive pass must not multiply by it a second time.
		bool ignoreAlphaWhenAdditive = false;
	};

	// The sprite one event of a sequence makes.
	struct EventSprite
	{
		std::shared_ptr<const EffectSprite> sprite;
		int frame = 0;              // model frame of the event
		int spawnAttachment = 0;    // where it appears
		int followAttachment = -1;  // >= 0: stays on this attachment
		float scale = 0.2f;         // model units per sprite pixel
		float life = 0.01f;         // seconds; drawn for one frame at least
		float frameRate = 20.0f;
		bool animate = false;
		bool loop = false;
		bool randomStart = true;    // first sprite frame is random
		bool alphaBlend = false;    // else additive
		bool onTop = false;         // drawn over the model
		int rollRange = 0;          // random roll in [0, rollRange) degrees
		float rise = 0.0f;          // units per second upwards
		float circle = 0.0f;        // radius of a circle it moves on
		// Some moving sprites appear only on every fifth call of the event.
		int every = 1;              // show one call out of this many
		int call = 0;               // which of the calls of one sequence run
		int callsPerRun = 1;
	};

	// One step of a weapon's "attach sprite" effect, run when a sequence starts.
	struct AttachStep
	{
		enum Flags
		{
			OneAttachment = 0x1,  // else attachments [0, attachment)
			KeepOthers = 0x4,     // else earlier non-persistent ones go
			OnTop = 0x8,
			Persistent = 0x10,
			PlayOnce = 0x20,
			RandomStart = 0x40,
			AlphaBlend = 0x80,
		};

		std::shared_ptr<const EffectSprite> sprite;  // null: a remove step
		bool remove = false;
		bool removePersistent = true;  // remove steps only
		bool skipIfLast = false;
		bool eachLoop = false;         // added again when the sequence starts over
		float delay = 0.0f;
		float life = -1.0f;            // < 0: until removed
		float scale = 1.0f;
		float fps = 10.0f;
		int attachment = 0;
		int flags = 0;
	};

	struct SequenceEffects
	{
		std::vector<EventSprite> events;
		std::vector<AttachStep> attach;
	};

	// A bodypart whose textures flow, speed in texture sizes per second.
	struct BodyPartScroll
	{
		int bodyPart = 0;
		float u = 0.0f;
		float v = 0.0f;
	};

	struct ModelEffects
	{
		std::vector<SequenceEffects> sequences;  // parallel to StudioModel::Sequences()
		std::vector<BodyPartScroll> scrolls;     // set by the weapon's code, not sprites
		bool Empty() const;
	};

	struct PartState
	{
		QString name;
		QJsonValue sequence;       // index or label; -1 follows the main model
		int skin = 0;              // -1 follows the main model
		int body = 0;              // -1 follows the main model
		float startFrame = 0.0f;
		float frameRate = 1.0f;    // multiplier of the sequence's fps
		bool isDefault = false;
	};

	struct PartSpec
	{
		QString path;              // "models/v_x_parts.mdl"
		std::vector<PartState> states;
	};

	// The weapon data for a model file name ("v_linkattacksg.mdl"), empty if
	// there is none.
	QJsonObject FindWeaponData(const QString &modelFileName);
	std::vector<PartSpec> WeaponParts(const QJsonObject &data);

	std::shared_ptr<const EffectSprite> MakeEffectSprite(const SpriteImage &image,
		const QString &gamePath);

	// Loads a sprite by game path ("sprites/muzzleflash469.spr"); null if the
	// archives don't have it.
	using SpriteLoader = std::function<std::shared_ptr<const EffectSprite>(const QString &)>;

	// Call after external .seq sequences were appended to the model.
	ModelEffects BuildModelEffects(const StudioModel &model, const QJsonObject &data,
		bool viewModel, const SpriteLoader &loadSprite);
}
