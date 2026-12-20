#include "CsoSkinTables.h"

#include <algorithm>
#include <cctype>

#include <QPainter>
#include <QRegularExpression>

namespace cso_skins
{
	const std::vector<HandType> &HandTypes()
	{
		static const std::vector<HandType> types =
		{
			{ QStringLiteral("MaleLong"), QStringLiteral("MaleLong.tga"),
			  QStringLiteral("cso_highq_hand__long_512.bmp"), 502, 512, 512, HandGender::Male },
			{ QStringLiteral("MaleShort"), QStringLiteral("MaleShort.tga"),
			  QStringLiteral("cso_highq_hand_512.bmp"), 505, 512, 512, HandGender::Male },
			{ QStringLiteral("FemaleLong"), QStringLiteral("FemaleLong.tga"),
			  QStringLiteral("cso_girl_hand_long.bmp"), 505, 512, 512, HandGender::Female },
			{ QStringLiteral("FemaleShort"), QStringLiteral("FemaleShort.tga"),
			  QStringLiteral("cso_girl_hand.bmp"), 506, 512, 512, HandGender::Female },
			{ QStringLiteral("MaleOrg"), QStringLiteral("MaleOrg.tga"),
			  QStringLiteral("hand.bmp"), 252, 256, 256, HandGender::Male },
		};
		return types;
	}

	QString ToLowerAscii(QString value)
	{
		for (QChar &c : value)
		{
			const ushort code = c.unicode();
			if (code >= 'A' && code <= 'Z')
				c = QChar(static_cast<ushort>(code + ('a' - 'A')));
		}
		return value;
	}

	std::vector<std::vector<QString>> ParseCsv(const QString &text)
	{
		std::vector<std::vector<QString>> rows;
		std::vector<QString> row;
		QString field;
		bool inQuotes = false;
		bool fieldStarted = false;
		bool rowStarted = false;

		const auto endField = [&]()
		{
			row.push_back(field.trimmed());
			field.clear();
			fieldStarted = false;
			rowStarted = true;
		};
		const auto endRow = [&]()
		{
			if (rowStarted || !field.isEmpty())
				endField();
			rows.push_back(row);
			row.clear();
			rowStarted = false;
		};

		for (int i = 0; i < text.size(); ++i)
		{
			const QChar c = text.at(i);
			if (inQuotes)
			{
				if (c == QLatin1Char('"'))
				{
					if (i + 1 < text.size() && text.at(i + 1) == QLatin1Char('"'))
					{
						field += QLatin1Char('"');
						++i;
					}
					else
						inQuotes = false;
				}
				else
					field += c;
				continue;
			}
			if (c == QLatin1Char('"') && !fieldStarted)
			{
				inQuotes = true;
				fieldStarted = true;
				rowStarted = true;
			}
			else if (c == QLatin1Char(','))
			{
				endField();
			}
			else if (c == QLatin1Char('\n') || c == QLatin1Char('\r'))
			{
				if (c == QLatin1Char('\r') && i + 1 < text.size() && text.at(i + 1) == QLatin1Char('\n'))
					++i;
				endRow();
			}
			else
			{
				field += c;
				fieldStarted = true;
				rowStarted = true;
			}
		}
		if (rowStarted || !field.isEmpty())
			endRow();
		return rows;
	}

	QString StripHandNamePrefix(QString name)
	{
		// CSO's "#WWWHHH" marker is exactly seven characters: '#' + six digits.
		if (name.size() > 7 && name.at(0) == QLatin1Char('#'))
		{
			bool digits = true;
			for (int i = 1; i <= 6; ++i)
			{
				if (!name.at(i).isDigit())
				{
					digits = false;
					break;
				}
			}
			if (digits)
				name.remove(0, 7);
		}
		return name;
	}

	int MatchHandType(const QString &textureName)
	{
		QString name = ToLowerAscii(StripHandNamePrefix(textureName));
		// Strip the extension on both sides so .bmp/.dds/.tga all match.
		const int dot = name.lastIndexOf(QLatin1Char('.'));
		if (dot >= 0)
			name.truncate(dot);

		const auto &types = HandTypes();
		for (int i = 0; i < static_cast<int>(types.size()); ++i)
		{
			QString record = ToLowerAscii(types[static_cast<size_t>(i)].texture);
			const int recordDot = record.lastIndexOf(QLatin1Char('.'));
			if (recordDot >= 0)
				record.truncate(recordDot);
			if (name == record)
				return i;
		}
		return -1;
	}

	std::vector<int> HandCandidates(int matchedType, const CharacterHands &entry)
	{
		std::vector<int> result;
		const auto &types = HandTypes();
		if (matchedType < 0 || matchedType >= static_cast<int>(types.size()))
			return result;

		const HandGender gender = types[static_cast<size_t>(matchedType)].gender;
		const auto available = [&](int index) -> bool
		{
			return entry.files.empty() || entry.files.count(types[static_cast<size_t>(index)].type) != 0;
		};

		// The exact record always comes first.
		if (available(matchedType))
			result.push_back(matchedType);

		// Same-gender siblings only. This is the whole fix: the reference
		// appends *all* other records, which lets a female buffclass tattoo be
		// drawn over a male hand model (and the other way round).
		for (int i = 0; i < static_cast<int>(types.size()); ++i)
		{
			if (i != matchedType && types[static_cast<size_t>(i)].gender == gender && available(i))
				result.push_back(i);
		}
		return result;
	}

	QImage PasteTattooOnSkin(const QImage &skin, const QImage &tattoo,
		int uvWidth, int uvHeight, int atlasWidth, int atlasHeight)
	{
		constexpr int kAtlasSize = 512;
		if (tattoo.isNull())
			return skin;
		if (skin.isNull() || uvWidth <= 0 || uvHeight <= 0 || atlasWidth <= 0 || atlasHeight <= 0)
			return tattoo;

		QImage atlas(kAtlasSize, kAtlasSize, QImage::Format_ARGB32);
		atlas.fill(Qt::transparent);

		const int skinW = std::clamp(uvWidth * kAtlasSize / atlasWidth, 1, kAtlasSize);
		const int skinH = std::clamp(uvHeight * kAtlasSize / atlasHeight, 1, kAtlasSize);
		{
			QPainter painter(&atlas);
			painter.setRenderHint(QPainter::SmoothPixmapTransform);
			painter.drawImage(QRect(0, 0, skinW, skinH), skin);
			painter.drawImage(QRect(0, kAtlasSize - tattoo.height(), tattoo.width(), tattoo.height()), tattoo);
		}
		return atlas;
	}

	void SkinTables::clear()
	{
		itemRows_.clear();
		classRows_.clear();
		paints_.clear();
		hands_.clear();
		paintSource_.clear();
		handsSource_.clear();
	}

	QString SkinTables::itemName(int id) const
	{
		const auto it = itemRows_.find(id);
		if (it == itemRows_.end() || it->second.size() < 2)
			return {};
		return it->second[1];
	}

	const std::vector<QString> *SkinTables::classRow(const QString &resource) const
	{
		const QString key = ToLowerAscii(resource);
		auto it = classRows_.find(key);
		if (it == classRows_.end() &&
			(key.endsWith(QStringLiteral("ct")) || key.endsWith(QStringLiteral("tr"))))
			it = classRows_.find(key.chopped(2));
		return it != classRows_.end() ? &it->second : nullptr;
	}

	QString SkinTables::className(const QString &resource) const
	{
		const std::vector<QString> *row = classRow(resource);
		return row != nullptr && row->size() >= 2 ? row->at(1) : QString();
	}

	QString SkinTables::source() const
	{
		QStringList parts;
		if (!paintSource_.isEmpty())
			parts << paintSource_;
		if (!handsSource_.isEmpty())
			parts << handsSource_;
		return parts.join(QStringLiteral("\n"));
	}

	void SkinTables::load(const QString &weaponPaintCsv, const QString &tattooCsv,
		const QString &itemCsv, const QStringList &allArchivePaths)
	{
		clear();

		// Names of item ids / character classes.
		if (!itemCsv.isEmpty())
		{
			for (const auto &row : ParseCsv(itemCsv))
			{
				if (row.size() < 6 || row[0].trimmed().isEmpty())
					continue;
				bool ok = false;
				const int id = row[0].trimmed().toInt(&ok);
				if (ok)
					itemRows_[id] = row;
				// Character classes have negative ids in tattoo.cso, so they
				// are found by their class name instead (row[3] == "Class").
				if (row.size() >= 4 && row[3].compare(QStringLiteral("Class"), Qt::CaseInsensitive) == 0)
					classRows_.emplace(ToLowerAscii(row[2]), row);
			}
		}
		// Weapon paints: (model, texture index, paint id) -> image, first row wins.
		if (!weaponPaintCsv.isEmpty())
		{
			auto rows = ParseCsv(weaponPaintCsv);
			if (!rows.empty())
				rows.erase(rows.begin());	// header

			std::set<std::tuple<QString, int, int>> seen;
			std::map<QString, std::map<int, std::vector<WeaponPaintTexture>>> byModel;
			for (const auto &row : rows)
			{
				if (row.size() < 4)
					continue;
				bool indexOk = false, idOk = false;
				const int index = row[1].trimmed().toInt(&indexOk);
				const int id = row[2].trimmed().toInt(&idOk);
				if (!indexOk || !idOk || index < 0 || id <= 0 || row[3].trimmed().isEmpty())
					continue;
				const QString model = ToLowerAscii(row[0].trimmed());
				if (!seen.emplace(model, index, id).second)
					continue;
				byModel[model][id].push_back({ index, row[3].trimmed() });
			}
			for (const auto &[model, paints] : byModel)
			{
				auto &entries = paints_[model];
				for (const auto &[id, textures] : paints)
				{
					WeaponPaint paint;
					paint.id = id;
					paint.name = itemName(id);
					paint.textures = textures;
					entries.push_back(std::move(paint));
				}
			}
			paintSource_ = QStringLiteral("WeaponPaint_Texture.csv");
		}

		// Character hands: gfx/tattoo/tattoo.cso rows (id, resource, tattooAble).
		if (!tattooCsv.isEmpty())
		{
			// Which hand types exist for each resource. This is the same scan
			// tools/gen_skin_configs.py does; the archive index is authoritative
			// about which gender files a buffclass character actually has.
			const QRegularExpression fileRe(QStringLiteral(
				"gfx/tattoo/([^/\\\\]+)_(male|female)(long|short|org)\\.(tga|dds)"),
				QRegularExpression::CaseInsensitiveOption);
			std::map<QString, std::set<QString>> available;
			for (const QString &path : allArchivePaths)
			{
				QString normalized = path;
				normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
				const QRegularExpressionMatch match = fileRe.match(normalized);
				if (!match.hasMatch())
					continue;
				const QString kind = ToLowerAscii(match.captured(2) + match.captured(3));
				if (kind == QStringLiteral("malelong"))
					available[ToLowerAscii(match.captured(1))].insert(QStringLiteral("MaleLong"));
				else if (kind == QStringLiteral("maleshort"))
					available[ToLowerAscii(match.captured(1))].insert(QStringLiteral("MaleShort"));
				else if (kind == QStringLiteral("femalelong"))
					available[ToLowerAscii(match.captured(1))].insert(QStringLiteral("FemaleLong"));
				else if (kind == QStringLiteral("femaleshort"))
					available[ToLowerAscii(match.captured(1))].insert(QStringLiteral("FemaleShort"));
				else if (kind == QStringLiteral("maleorg"))
					available[ToLowerAscii(match.captured(1))].insert(QStringLiteral("MaleOrg"));
			}

			for (const auto &row : ParseCsv(tattooCsv))
			{
				if (row.size() < 3)
					continue;
				bool ok = false;
				const int id = row[0].trimmed().toInt(&ok);
				if (!ok || row[1].trimmed().isEmpty())
					continue;

				CharacterHands entry;
				entry.id = id;
				entry.resource = row[1].trimmed();
				entry.tattooAble = row[2].trimmed() == QStringLiteral("1");
				entry.name = id < 0 ? className(entry.resource) : itemName(id);
				if (entry.name.isEmpty())
					entry.name = itemName(id);

				const auto it = available.find(ToLowerAscii(entry.resource));
				if (it != available.end())
					entry.files = it->second;
				hands_.push_back(std::move(entry));
			}
			handsSource_ = QStringLiteral("tattoo.cso");
		}
	}

	const std::vector<WeaponPaint> &SkinTables::paintsFor(const QString &modelFileName) const
	{
		static const std::vector<WeaponPaint> empty;
		const qsizetype slash = std::max(modelFileName.lastIndexOf(QLatin1Char('/')),
			modelFileName.lastIndexOf(QLatin1Char('\\')));
		const QString name = ToLowerAscii(modelFileName.mid(slash + 1));
		const auto it = paints_.find(name);
		return it != paints_.end() ? it->second : empty;
	}

	const CharacterHands *SkinTables::findHands(const QString &resource) const
	{
		for (const auto &entry : hands_)
		{
			if (entry.resource.compare(resource, Qt::CaseInsensitive) == 0)
				return &entry;
		}
		return nullptr;
	}
}
