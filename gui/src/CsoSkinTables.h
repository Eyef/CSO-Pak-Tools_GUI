#pragma once

#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <QImage>
#include <QString>
#include <QStringList>

namespace cso_skins
{
	// The five hand-texture records of hw.dll's hand table (off_18175B0F0).
	// `texture` is the name of the view model texture that the game replaces;
	// `file` is the suffix of gfx/tattoo/<resource>_<file>. The gender is
	// derived from the record and is what stops a female-only buffclass
	// texture from being put on a male hand model (the bug of the reference
	// viewer, which tries all five records when the matched one is missing).
	enum class HandGender
	{
		Male,
		Female
	};

	struct HandType
	{
		QString type;		// "MaleLong"
		QString file;		// "MaleLong.tga"
		QString texture;	// "cso_highq_hand__long_512.bmp" (name in the .mdl)
		int matchHeight = 0;	// texture height selecting the UV size below
		int width = 0;
		int height = 0;
		HandGender gender = HandGender::Male;
	};

	const std::vector<HandType> &HandTypes();

	struct CharacterHands
	{
		int id = 0;			// <0: character class, >0: tattoo item
		QString resource;	// name in gfx/tattoo/<resource>_<type>.tga
		QString name;
		bool tattooAble = false;
		// Hand types actually present in the archives for this resource.
		// Empty when the archive index was not available; used only to narrow
		// the candidates, never to allow a cross-gender match.
		std::set<QString> files;
	};

	struct WeaponPaintTexture
	{
		int index = -1;		// raw texture index in the .mdl
		QString file;		// game path of the replacement image
	};

	struct WeaponPaint
	{
		int id = 0;
		QString name;
		std::vector<WeaponPaintTexture> textures;
	};

	// CSV with quoted fields, escaped quotes and CRLF, like the game's tables.
	std::vector<std::vector<QString>> ParseCsv(const QString &text);

	// Lowercase using ASCII only (texture names and table keys are ASCII).
	QString ToLowerAscii(QString value);

	// Drops a leading "#WWWHHH" marker (e.g. "#512512CSO_Girl_Hand_long.bmp").
	// Plain '#' markers used for external textures are left as they are; the
	// caller may strip those separately.
	QString StripHandNamePrefix(QString name);

	// Index into HandTypes() for a model texture name, -1 if it isn't a hand.
	int MatchHandType(const QString &textureName);

	// The only place where replacement hand files are chosen. The matched
	// record comes first, then the other records OF THE SAME GENDER in table
	// order. The opposite gender is never tried, even when the matched
	// resource has no file at all -- that is exactly the bug being avoided.
	std::vector<int> HandCandidates(int matchedType, const CharacterHands &entry);

	// Forearm-only tattoos (<512px) are pasted onto the bottom left of a
	// 512x512 copy of the model's own hand skin, as hw.dll sub_180B7CDC0 does.
	QImage PasteTattooOnSkin(const QImage &skin, const QImage &tattoo,
		int uvWidth, int uvHeight, int atlasWidth, int atlasHeight);

	// Parsed contents of the game's paint and hand tables. All text is passed
	// in already decoded (UTF-8); only the archive entries and the resulting
	// selections live in MainWindow.
	class SkinTables
	{
	public:
		void clear();

		void load(const QString &weaponPaintCsv, const QString &tattooCsv,
			const QString &itemCsv, const QStringList &allArchivePaths);

		bool hasPaints() const { return !paints_.empty(); }
		bool hasHands() const { return !hands_.empty(); }
		QString source() const;

		// Empty when the model has no paints in the table.
		const std::vector<WeaponPaint> &paintsFor(const QString &modelFileName) const;
		const std::vector<CharacterHands> &hands() const { return hands_; }
		const CharacterHands *findHands(const QString &resource) const;

	private:
		std::map<int, std::vector<QString>> itemRows_;
		std::map<QString, std::vector<QString>> classRows_;	// lowercase class name -> Item.csv row
		std::map<QString, std::vector<WeaponPaint>> paints_;	// lowercase model file name
		std::vector<CharacterHands> hands_;
		QString paintSource_;
		QString handsSource_;

		QString itemName(int id) const;
		QString className(const QString &resource) const;
		const std::vector<QString> *classRow(const QString &resource) const;
	};
}
