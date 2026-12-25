#include "ModelEffects.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <utility>

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

namespace cso_gui
{
	namespace
	{
		QJsonObject ReadJsonObject(const QString &path)
		{
			QFile file(path);
			if (!file.open(QIODevice::ReadOnly))
				return {};
			QByteArray bytes = file.readAll();
			if (bytes.startsWith("\xEF\xBB\xBF"))
				bytes.remove(0, 3);
			return QJsonDocument::fromJson(bytes).object();
		}

		const QJsonObject &BuiltInData()
		{
			static const QJsonObject data = ReadJsonObject(QStringLiteral(":/cso_weapon_data.json"));
			return data;
		}

		// ---- "#I469 S0.16 F0 P30 T999 A1 L0 O0 U1 D1 H1" --------------------

		// hw.dll reads digits and '.' only (no sign).
		float ReadEventNumber(const char *&p)
		{
			float value = 0.0f;
			float place = 0.0f;  // 0 before the decimal point
			for (; (*p >= '0' && *p <= '9') || *p == '.'; ++p)
			{
				if (*p == '.')
				{
					if (place == 0.0f)
						place = 0.1f;
				}
				else if (place == 0.0f)
					value = value * 10.0f + static_cast<float>(*p - '0');
				else
				{
					value += static_cast<float>(*p - '0') * place;
					place *= 0.1f;
				}
			}
			return value;
		}

		struct EffectOptions
		{
			int sprite = 1;         // I: sprites/muzzleflash<I>.spr
			float scale = 0.2f;     // S
			int roll = 0;           // R: 1 = random 0..20, 2 = random 0..359
			bool randomStart = true;// F
			int frameRate = 20;     // P
			float life = 0.01f;     // T, seconds
			bool animate = false;   // A
			bool loop = false;      // L
			bool alphaBlend = false;// D
			int follow = -1;        // X: follows this attachment
			bool onTop = false;     // U
		};

		// hw.dll R_MuzzleFlash2: letter + number pairs, one character skipped
		// after each.
		EffectOptions ParseEffectOptions(const std::string &options)
		{
			EffectOptions info;
			const char *p = options.c_str();
			if (*p != '#')
				return info;
			++p;
			while (*p)
			{
				const char key = *p;
				if (key == 'U')
				{
					info.onTop = true;
					++p;
				}
				else if (std::string("ADEFHILOPQRSTX").find(key) != std::string::npos)
				{
					++p;
					const float value = ReadEventNumber(p);
					const int whole = static_cast<int>(value);
					switch (key)
					{
					case 'A': info.animate = whole != 0; break;
					case 'D': info.alphaBlend = whole != 0; break;
					case 'F': info.randomStart = whole != 0; break;
					case 'I': info.sprite = whole; break;
					case 'L': info.loop = whole != 0; break;
					case 'P': info.frameRate = whole; break;
					case 'R': info.roll = whole; break;
					case 'S': info.scale = value; break;
					case 'T': info.life = value; break;
					case 'X': info.follow = whole; break;
					default: break;
					}
				}
				if (!*p)
					break;
				++p;
			}
			return info;
		}

		bool IsEffectEvent(const StudioModel::Event &event)
		{
			return event.event >= 5000 && !event.options.empty() && event.options.front() == '#';
		}

		bool IsMuzzleEvent(int event)
		{
			return event >= 5001 && event <= 5191 && event % 10 == 1;
		}

		QString MuzzleSpritePath(int number)
		{
			return QStringLiteral("sprites/muzzleflash%1.spr").arg(number);
		}

		bool MakeEffectEvent(const StudioModel::Event &event, const SpriteLoader &load, EventSprite &out)
		{
			const EffectOptions info = ParseEffectOptions(event.options);
			if (info.sprite < 1 || info.sprite > 1024)
				return false;
			out.sprite = load(MuzzleSpritePath(info.sprite));
			if (!out.sprite)
				return false;
			out.frame = event.frame;
			out.spawnAttachment = (event.event - 5000) / 10;
			out.followAttachment = info.follow;
			out.scale = info.scale;
			out.frameRate = static_cast<float>(info.frameRate);
			out.animate = info.animate;
			out.loop = info.loop;
			out.randomStart = info.randomStart;
			out.alphaBlend = info.alphaBlend;
			out.onTop = info.onTop;
			out.rollRange = info.roll == 1 ? 21 : (info.roll == 2 ? 360 : 0);
			float life = info.life;
			// "Until the last frame": an animation played once.
			if (info.animate && !info.loop && life >= 998.0f && info.frameRate != 0)
				life = static_cast<float>(out.sprite->frames.size()) / static_cast<float>(info.frameRate);
			out.life = life;  // 0.01 by default: a single frame
			return true;
		}

		// The classic numeric muzzle flash, client.dll HUD_StudioEvent ->
		// hw.dll R_MuzzleFlash: [hundred-thousands][+10000 view model]
		// [thousands: style][hundreds: no roll][tens: scale][units: sprite].
		bool MakeNumericFlash(const StudioModel::Event &event, bool viewModel,
			const SpriteLoader &load, EventSprite &out)
		{
			const int option = std::max(std::atoi(event.options.c_str()), 0) + (viewModel ? 10000 : 0);
			int rest = option % 100000;
			bool viewOption = false;
			if (rest >= 10000)
			{
				rest -= 10000;
				viewOption = true;
			}
			const int style = rest / 1000;
			const int hundreds = (rest % 1000) / 100;
			const int tens = (rest % 100) / 10;
			int sprite = (rest % 10) + 10 * (option / 100000);
			if (sprite == 3)
				sprite = 0;
			else if (sprite > 3)
				--sprite;

			out.sprite = load(MuzzleSpritePath(sprite + 1));
			if (!out.sprite)
				return false;
			out.frame = event.frame;
			out.spawnAttachment = (event.event - 5000) / 10;
			out.scale = tens == 0 ? 0.5f : static_cast<float>(tens) * 0.1f;
			if (style == 9)
				out.scale = static_cast<float>(tens);
			out.rollRange = hundreds == 1 ? 0 : (sprite != 0 ? 360 : 21);
			out.life = 0.01f;

			// View model styles 1-4 are moving sprites (music notes and such).
			if (viewOption && style >= 1 && style <= 4)
			{
				out.animate = true;
				out.loop = true;
				out.frameRate = style == 3 ? 20.0f : 23.0f;
				out.randomStart = style != 3;
				out.life = style == 2 ? 0.8f : (style == 3 ? 0.5f : 1.0f);
				out.rise = style == 2 ? 15.0f : (style == 3 ? 0.0f : 25.0f);
				out.circle = style == 1 ? 10.0f : (style == 4 ? 5.0f : 0.0f);
				if (style == 4)
					out.scale = 0.05f;
				if (style == 1 || style == 4)
					out.every = 5;
			}
			return true;
		}

		// ---- weapon data ---------------------------------------------------

		// "sequence": a label ('*' = any text) or an index, or a list of them.
		bool SequenceMatches(const QJsonValue &selector, int index, const QString &label)
		{
			if (selector.isArray())
			{
				for (const QJsonValue &item : selector.toArray())
					if (SequenceMatches(item, index, label))
						return true;
				return false;
			}
			if (selector.isDouble())
				return selector.toInt() == index;
			if (!selector.isString())
				return false;
			const QRegularExpression pattern(
				QRegularExpression::wildcardToRegularExpression(selector.toString()),
				QRegularExpression::CaseInsensitiveOption);
			return pattern.match(label).hasMatch();
		}

		// The value the viewer assumes for a variable of the weapon's code:
		// what the sequence implies, else the default.
		QJsonValue VariableValue(const QJsonObject &data, const QString &name,
			int sequence, const QString &label)
		{
			if (name == QStringLiteral("gameId"))
				return data.value(name).toArray().first();
			const QJsonObject variable = data.value(QStringLiteral("variables")).toObject()
				.value(name).toObject();
			for (const QJsonValue &rule : variable.value(QStringLiteral("setBySequences")).toArray())
			{
				const QJsonObject object = rule.toObject();
				if (SequenceMatches(object.value(QStringLiteral("sequence")), sequence, label))
					return object.value(QStringLiteral("value"));
			}
			const QJsonArray values = variable.value(QStringLiteral("values")).toArray();
			QJsonValue value = values.first().toObject().value(QStringLiteral("value"));
			for (const QJsonValue &item : values)
			{
				if (item.toObject().value(QStringLiteral("isDefault")).toBool())
					value = item.toObject().value(QStringLiteral("value"));
			}
			return value.isArray() ? value.toArray().first() : value;
		}

		bool ConditionsHold(const QJsonObject &data, const QJsonValue &when,
			int sequence, const QString &label)
		{
			const QJsonObject tests = when.toObject();
			for (auto it = tests.begin(); it != tests.end(); ++it)
			{
				const QJsonValue value = VariableValue(data, it.key(), sequence, label);
				if (value.isUndefined())
					return false;
				if (!it.value().isObject())
				{
					if (value != it.value())
						return false;
					continue;
				}
				const QJsonObject ops = it.value().toObject();
				int number = value.toInt();
				const int mod = ops.value(QStringLiteral("mod")).toInt();
				if (mod != 0)
					number %= mod;
				for (auto op = ops.begin(); op != ops.end(); ++op)
				{
					const int other = op.value().toInt();
					if ((op.key() == QStringLiteral("==") && !(number == other)) ||
						(op.key() == QStringLiteral("!=") && !(number != other)) ||
						(op.key() == QStringLiteral("<") && !(number < other)) ||
						(op.key() == QStringLiteral("<=") && !(number <= other)) ||
						(op.key() == QStringLiteral(">") && !(number > other)) ||
						(op.key() == QStringLiteral(">=") && !(number >= other)))
						return false;
				}
			}
			return true;
		}

		void AddAttachSteps(const QJsonObject &data, int sequence, const QString &label,
			const SpriteLoader &load, std::vector<AttachStep> &out)
		{
			for (const QJsonValue &effectValue : data.value(QStringLiteral("effects")).toArray())
			{
				const QJsonObject effect = effectValue.toObject();
				if (!SequenceMatches(effect.value(QStringLiteral("sequence")), sequence, label) ||
					!ConditionsHold(data, effect.value(QStringLiteral("when")), sequence, label))
					continue;
				for (const QJsonValue &stepValue : effect.value(QStringLiteral("steps")).toArray())
				{
					const QJsonObject object = stepValue.toObject();
					if (object.value(QStringLiteral("type")).toString() != QStringLiteral("attach") ||
						!ConditionsHold(data, object.value(QStringLiteral("when")), sequence, label))
						continue;
					const QString type = object.value(QStringLiteral("attachType")).toString();
					AttachStep step;
					step.eachLoop = effect.value(QStringLiteral("eachSequenceLoop")).toBool();
					step.delay = static_cast<float>(object.value(QStringLiteral("delay")).toDouble());
					if (type == QStringLiteral("spriteRemove"))
					{
						step.remove = true;
						step.removePersistent = object.value(QStringLiteral("mode")).toInt() == 0;
					}
					else if (type == QStringLiteral("sprite"))
					{
						const QJsonValue path = object.value(QStringLiteral("path"));
						step.sprite = load(path.isArray()
							? path.toArray().first().toString() : path.toString());
						if (!step.sprite)
							continue;
						step.skipIfLast = object.value(QStringLiteral("skipIfLast")).toBool();
						step.life = static_cast<float>(object.value(QStringLiteral("life")).toDouble(-1.0));
						step.scale = static_cast<float>(object.value(QStringLiteral("sizeScale")).toDouble(1.0));
						step.fps = static_cast<float>(object.value(QStringLiteral("fps")).toDouble(10.0));
						step.attachment = object.value(QStringLiteral("attachment")).toInt();
						step.flags = object.value(QStringLiteral("flags")).toInt();
					}
					else
						continue;
					out.push_back(std::move(step));
				}
			}
			std::stable_sort(out.begin(), out.end(),
				[](const AttachStep &a, const AttachStep &b) { return a.delay < b.delay; });
		}

		// A weaponFire entry that adds a shot: for models whose fire sequences
		// have no muzzle event of their own.
		bool AddsShot(const QJsonObject &data, int sequence, const QString &label)
		{
			for (const QJsonValue &value : data.value(QStringLiteral("events")).toArray())
			{
				const QJsonObject event = value.toObject();
				if (event.value(QStringLiteral("type")).toString() != QStringLiteral("weaponFire") ||
					event.contains(QStringLiteral("id")) ||
					event.contains(QStringLiteral("overrideEventIndex")) ||
					event.value(QStringLiteral("mode")).toInt() > 1)
					continue;
				if (SequenceMatches(event.value(QStringLiteral("sequence")), sequence, label))
					return true;
			}
			return false;
		}
	}

	bool ModelEffects::Empty() const
	{
		return std::all_of(sequences.begin(), sequences.end(), [](const SequenceEffects &s)
			{ return s.events.empty() && s.attach.empty(); });
	}

	QJsonObject FindWeaponData(const QString &modelFileName)
	{
		const QString name = modelFileName.toLower();
		if (!name.endsWith(QStringLiteral(".mdl")))
			return {};
		QString key = QStringLiteral("models/") + name;

		const QJsonObject userFile = ReadJsonObject(QCoreApplication::applicationDirPath() +
			QStringLiteral("/data/csomv/clients/%1.client.json").arg(name.chopped(4)));
		const QJsonObject userEntry = userFile.value(QStringLiteral("models")).toObject()
			.value(key).toObject();
		if (!userEntry.isEmpty())
			return userEntry;

		const QJsonObject models = BuiltInData().value(QStringLiteral("models")).toObject();
		if (!models.contains(key))
			key = BuiltInData().value(QStringLiteral("aliases")).toObject().value(key).toString();
		return models.value(key).toObject();
	}

	std::vector<PartSpec> WeaponParts(const QJsonObject &data)
	{
		std::vector<PartSpec> parts;
		for (const QJsonValue &partValue : data.value(QStringLiteral("viewModelParts")).toArray())
		{
			const QJsonObject object = partValue.toObject();
			PartSpec part;
			part.path = object.value(QStringLiteral("path")).toString();
			if (part.path.isEmpty())
				continue;
			for (const QJsonValue &stateValue : object.value(QStringLiteral("states")).toArray())
			{
				const QJsonObject item = stateValue.toObject();
				PartState state;
				state.name = item.value(QStringLiteral("name")).toString();
				state.sequence = item.contains(QStringLiteral("sequence"))
					? item.value(QStringLiteral("sequence")) : QJsonValue(0);
				state.skin = item.value(QStringLiteral("skin")).toInt(0);
				state.body = item.value(QStringLiteral("body")).toInt(0);
				state.startFrame = static_cast<float>(item.value(QStringLiteral("startFrame")).toDouble(0.0));
				state.frameRate = static_cast<float>(item.value(QStringLiteral("frameRate")).toDouble(1.0));
				state.isDefault = item.value(QStringLiteral("isDefault")).toBool();
				part.states.push_back(std::move(state));
			}
			if (part.states.empty())
				part.states.push_back(PartState{ QStringLiteral("Idle"), QJsonValue(0) });
			parts.push_back(std::move(part));
		}
		return parts;
	}

	std::shared_ptr<const EffectSprite> MakeEffectSprite(const SpriteImage &image,
		const QString &gamePath)
	{
		// A few sprites need the origin the engine gives them.
		const QJsonArray origin = BuiltInData().value(QStringLiteral("sprites")).toObject()
			.value(gamePath.toLower()).toObject().value(QStringLiteral("origin")).toArray();

		auto sprite = std::make_shared<EffectSprite>();
		constexpr int kSprAdditive = 1;
		sprite->ignoreAlphaWhenAdditive = image.version == 2 && image.texFormat == kSprAdditive;
		for (const SpriteImage::Frame &source : image.frames)
		{
			EffectSprite::Frame frame;
			frame.image = source.image;
			if (origin.size() == 2)
			{
				frame.left = static_cast<float>(origin[0].toInt());
				frame.up = static_cast<float>(origin[1].toInt());
			}
			else if (image.version == 3)  // no origin in the file: centred
			{
				frame.left = static_cast<float>(-(source.image.width() / 2));
				frame.up = static_cast<float>(source.image.height() / 2);
			}
			else
			{
				frame.left = static_cast<float>(source.originX);
				frame.up = static_cast<float>(source.originY);
			}
			sprite->frames.push_back(std::move(frame));
		}
		if (sprite->frames.empty())
			return nullptr;
		return sprite;
	}

	ModelEffects BuildModelEffects(const StudioModel &model, const QJsonObject &data,
		bool viewModel, const SpriteLoader &loadSprite)
	{
		ModelEffects effects;
		const auto &sequences = model.Sequences();
		effects.sequences.resize(sequences.size());

		// The model's first muzzle event, whatever it is: the flash of a shot
		// that AddsShot adds.
		const StudioModel::Event *firstMuzzle = nullptr;

		for (size_t i = 0; i < sequences.size(); ++i)
		{
			std::set<std::pair<int, int>> seen;
			for (const StudioModel::Event &event : sequences[i].events)
			{
				if (!firstMuzzle && IsMuzzleEvent(event.event))
					firstMuzzle = &event;
				// The client drops a client event that repeats within 1/30 s
				// with the same number on the same frame, so of two such
				// events only the first one is ever seen.
				if (event.event >= 5000 && !seen.insert({ event.event, event.frame }).second)
					continue;
				EventSprite sprite;
				if (IsEffectEvent(event))
				{
					if (!MakeEffectEvent(event, loadSprite, sprite))
						continue;
				}
				else if (IsMuzzleEvent(event.event))
				{
					if (!MakeNumericFlash(event, viewModel, loadSprite, sprite))
						continue;
				}
				else
					continue;
				effects.sequences[i].events.push_back(std::move(sprite));
			}

			int calls = 0;
			for (EventSprite &sprite : effects.sequences[i].events)
			{
				if (sprite.every > 1)
					sprite.call = calls++;
			}
			for (EventSprite &sprite : effects.sequences[i].events)
				sprite.callsPerRun = std::max(calls, 1);
		}

		if (data.isEmpty())
			return effects;

		// The engine's SetUVScroll(u, v) for a bodypart: speed = value / 255.
		for (const QJsonValue &value : data.value(QStringLiteral("bodypartEffects")).toArray())
		{
			const QJsonObject item = value.toObject();
			if (item.value(QStringLiteral("type")).toString() != QStringLiteral("uvScroll"))
				continue;
			effects.scrolls.push_back({ item.value(QStringLiteral("bodypart")).toInt(-1),
				static_cast<float>(item.value(QStringLiteral("u")).toDouble()) / 255.0f,
				static_cast<float>(item.value(QStringLiteral("v")).toDouble()) / 255.0f });
		}

		// An added shot repeats the flash of the first muzzle event, but only a
		// numeric one: a "#..." effect belongs to its own animation.
		EventSprite flash;
		const bool haveFlash = firstMuzzle && !IsEffectEvent(*firstMuzzle) &&
			MakeNumericFlash(*firstMuzzle, viewModel, loadSprite, flash);

		for (size_t i = 0; i < sequences.size(); ++i)
		{
			const QString label = QString::fromStdString(sequences[i].label);
			const int index = static_cast<int>(i);
			AddAttachSteps(data, index, label, loadSprite, effects.sequences[i].attach);
			if (haveFlash && AddsShot(data, index, label))
			{
				EventSprite shot = flash;
				shot.frame = 0;
				shot.call = 0;
				shot.callsPerRun = 1;
				effects.sequences[i].events.push_back(std::move(shot));
			}
		}
		return effects;
	}
}
