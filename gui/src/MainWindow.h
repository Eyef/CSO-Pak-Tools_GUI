#pragma once
#include <memory>

#include <list>
#include <map>

#include <set>
#include <unordered_map>

#include <vector>
#include <QCheckBox>
#include <QComboBox>
#include <QGroupBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QLabel>
#include <QMainWindow>
#include <QMediaPlayer>
#include <QAudioOutput>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTemporaryFile>
#include <QTimer>
#include <QTreeView>
#include <QVideoWidget>

#include "CsoDecoder.h"
#include "DdsImage.h"
#include "BspMap.h"
#include "BspViewWidget.h"
#include "CsoSkinTables.h"
#include "ModelEffects.h"
#include "ModelViewWidget.h"
#include "PakArchive.h"
#include "NarArchive.h"
#include "PakTreeModel.h"
#include "SpriteImage.h"
#include "Wad3Archive.h"
#include "StudioModel.h"

class QMenu;
class QDockWidget;
class QLineEdit;

class MainWindow : public QMainWindow
{
	Q_OBJECT

public:
	explicit MainWindow(QWidget *parent = nullptr);

protected:
	void resizeEvent(QResizeEvent *event) override;

private slots:
	void OnOpenPak();
	void OnOpenPaks();
	void OnOpenPaksWithNars();
	void OnOpenPakFolder();
	void OnShowAutoNarToggled(bool show);
	void OnSearchNeighborSeqToggled(bool on);
	void OnSearchNeighborTablesToggled(bool on);
	void OnExtractAll();
	void OnExtractSelected();
	void OnExtractSelectedDecoded();
	void OnPackDirectory();
	void OnPatchArchive();
	void OnPackNar();
	void OnPatchNar();
	void OnUnpackNar();
	void OnVerifyNarIntegrity();
	void OnCurrentChanged(const QModelIndex &current, const QModelIndex &previous);
	void OnTreeDoubleClicked(const QModelIndex &index);
	void OnTreeContextMenu(const QPoint &pos);
	void OnFitToWindowToggled(bool checked);
	void OnPlayPauseClicked();
	void OnMediaSliderMoved(int valueMs);
	void OnMediaPositionChanged(qint64 positionMs);
	void OnMediaDurationChanged(qint64 durationMs);
	void OnMediaPlaybackStateChanged(QMediaPlayer::PlaybackState state);
	void OnModelSkinChanged(int index);
	void OnModelSequenceChanged(int index);
	void OnModelFrameSliderMoved(int frame);
	void OnModelPlayToggled(bool play);
	void OnModelWireframeToggled(bool enabled);
	void OnBspWireframeToggled(bool enabled);
	void OnSaveModelScreenshot();
	void OnSaveBspScreenshot();
	void OnModelTextureChanged(int index);
	void OnReskinPaintChanged(int index);
	void OnReskinHandsChanged(int index);
	void OnReskinReload();
	void ExportModelTexture();
	void OnModelForceAdditiveToggled(bool checked);
	void LoadTexturesFromFolder();
	void OnLightAnglesChanged();
	void OnResetLightClicked();
	void OnModelAnimationTick();
	void OnSpriteFrameSliderMoved(int frame);
	void OnSpritePlayToggled(bool play);
	void OnSpriteAnimationTick();
	void OnSpriteFitToWindowToggled(bool checked);
	void OnSearchResultChanged(int currentRow, int currentColumn, int previousRow, int previousColumn);
	void OnSearchResultDoubleClicked(int row, int column);

private:
	void BuildUi();
	// Asks for a .png path (remembering the folder) and writes the image.
	void SaveScreenshotImage(const QImage &image, const QString &suggestedBaseName,
		const QString &dialogTitle);
	void BuildMenusAndToolbar();
	void LoadPak(const QString &path);
	// autoNar: also pull sibling/parent .nar archives in (CSO keeps models
	// there). Auto-loaded .nars resolve textures/models but stay hidden
	// from the tree unless shown (see showAutoNar_).
	void LoadPaks(const QStringList &paths, bool autoNar);
	// Rebuilds the tree from loaded archives, honouring showAutoNar_.
	void RebuildTreeViews();
	bool HasArchives() const { return !archives_.empty() || !narArchives_.empty(); }
	size_t TotalEntryCount() const;
	void AddRecentFile(const QString &path);
	void UpdateRecentFilesMenu();

	// One concrete file inside a loaded archive of either kind (.pak or
	// .nar). .nar files hold most CSO models, so every BSP-placed-file
	// lookup (models, sprites, wad textures) goes through this.
	struct FoundEntry
	{
		const cso_pak::PakArchive *pak = nullptr;
		const cso_pak::PakArchive::Entry *pakEntry = nullptr;
		const cso_pak::NarArchive *nar = nullptr;
		const cso_pak::NarArchive::Entry *narEntry = nullptr;

		bool valid() const { return pakEntry != nullptr || narEntry != nullptr; }
		// Reads + decodes the entry (throws on failure).
		std::vector<uint8_t> extract() const;
		// Lowercase file extension without the dot (for image decoders).
		QString extension() const;
		// File name (last path component) for display and v_ detection.
		QString fileName() const;
		// Full internal path for display.
		QString displayPath() const;
		// "archive-file:entry-path" for messages and cache keys.
		QString sourceName() const;
		// Just the archive file name (no entry path).
		QString archiveName() const;
	};

	// One row of the file-name search: the concrete entry plus the indices
	// needed to reveal the same file in the tree.
	struct SearchHit
	{
		FoundEntry entry;
		int pakIndex = -1;
		int narIndex = -1;
		int entryIndex = -1;
		QString name;
		QString path;
		QString archiveName;
	};

	// Same node resolved as a .pak-or-.nar entry (for tree nodes of either
	// kind); invalid when the node isn't a plain file.
	FoundEntry ResolveFoundEntry(const QModelIndex &index) const;

	// File-name search across every loaded archive, including auto-loaded
	// .nars that are hidden from the tree. Results go to the search dock;
	// selecting a row previews the file, double-clicking reveals it in the
	// tree when that archive is shown there.
	void FocusSearch();
	void RunSearch();
	void ShowSearchHit(int row);
	void RevealSearchHit(int row);
	void RevealEntry(int pakIndex, int narIndex, int entryIndex);

	void ShowPreviewForFoundEntry(const FoundEntry &ref);
	void ShowPlaceholder(const QString &message);
	void ShowText(const QString &text);
	void ShowImage(const QImage &image);
	void ShowCsv(const std::vector<uint8_t> &data);
	void ShowCso(const FoundEntry &ref, std::vector<uint8_t> data);
	void ShowMedia(const std::vector<uint8_t> &data, const QString &displayName, const QString &fileExtension);
	void StopMediaPlayback();
	void ShowModel(const FoundEntry &ref, const std::vector<uint8_t> &data);
	// Reads the game's weapon-paint / tattoo tables and Item.csv names from
	// the loaded archives. Called once per archive set.
	void LoadSkinTables();
	// Replaces the current model's textures with the selected paint and hand
	// textures, then rebuilds the GPU textures. The hand side only ever uses
	// hand files of the same gender as the model's own hand texture.
	void ApplyReskin();
	// Refills the two reskin combos from the loaded tables, keeping the
	// current selections. Also called once after an archive set is loaded.
	void RefreshReskinCombos();
	// CSO keeps part of a model's animations in companion files named
	// "<model name><N>.seq" next to "<model name>.mdl" (see
	// StudioModel::AppendExternalSequences). Finds them in the loaded
	// archives (the model's own archive first, then the others) and, when
	// searchNeighborSeq_ is on, in the .pak/.nar files lying next to the
	// loaded ones, and appends their sequences to `model` in ascending N
	// order. Fills externalSeqInfo_ / externalSeqBase_ for the sequence panel.
	void LoadExternalSequences(const std::shared_ptr<cso_gui::StudioModel> &model,
		const FoundEntry &modelRef);
	// Opens (once per loaded archive set) every .pak/.nar that lies next to
	// the loaded archives and is not loaded yet into neighborArchives_ /
	// neighborNarArchives_. Only the entry tables are read. Returns false if
	// the user cancelled before the scan finished; such a scan is not retried
	// implicitly for every model, but an explicit table reload may retry it.
	bool EnsureNeighborArchivesLoaded(bool retryIfCanceled = false);
	void ShowBsp(const FoundEntry &ref, const std::vector<uint8_t> &data);
	// Resolves one .wad file to its textures (lowercase name -> image),
	// searching loaded archives, texture folders, then neighbouring .pak
	// files. Results (including misses) are cached for the session.
	std::map<QString, QImage> ResolveWadFile(const QString &wadFileName);
	void StopModelPlayback();
	void RebuildModelControls();

	// Resolves any texture a model only *references* by name (its embedded
	// copy is a tiny placeholder, or CSO's own "#"-prefixed external-texture
	// naming convention) against other entries in the currently open pak,
	// and swaps in the decoded image via StudioModel::SetTextureImage.
	static bool TextureLooksExternal(const cso_gui::StudioModel::Texture &tex);
	// UV coordinate size of a model texture: hw.dll takes it from a leading
	// "#WWWHHH" name, otherwise from the stored width/height.
	static void ModelUvSize(const cso_gui::StudioModel::Texture &tex, int &width, int &height);
	static QImage DecodeImageData(const std::vector<uint8_t> &data, const QString &extension);
	static QImage DecodeImageFile(const QString &path);
	static bool FileMatchesTextureName(const QString &path, const std::string &textureName);
	// Same filename search as above, but across .pak AND .nar archives
	// (session neighbours included). For BSP-placed content, whose files
	// mostly live in .nar.
	FoundEntry FindTextureFile(const std::string &textureName) const;
	// Loads the texture-twin of a textureless world model (w_50ae_big.mdl
	// pairs with w_50ae_bigt.mdl, which holds the texture table the
	// geometry file lacks). Searches loaded archives, then the remembered
	// and bundled loose folders. Returns null when there is no twin.
	// modelPath is the model's own internal path (any separators/case).
	std::shared_ptr<cso_gui::StudioModel> LoadTwinTextureModel(
		const QString &modelPath) const;
	// Finds an archive entry by its internal path (slashes normalized,
	// case-insensitive), searching loaded .pak/.nar archives then session
	// neighbours. Used for map-placed .mdl/.spr files named by BSP point
	// entities.
	FoundEntry FindArchiveEntryByPath(const QString &internalPath) const;
	FoundEntry FindArchiveEntryByPathUncached(const QString &internalPath) const;
	// File-name index for the lookups above: hundreds of archives otherwise
	// mean a linear scan of every entry for every paint/hand image. Every
	// entry is kept under its basename in archive order, so lookups still
	// return the first archive-order match exactly like the old linear scan.
	struct IndexedPath
	{
		QString fullPath;	// normalized, lowercase, '/' separators
		FoundEntry entry;
	};
	void BuildPathIndex();
	std::unordered_map<QString, std::vector<IndexedPath>> pathIndex_;
	// Same lookup for the game's own tables, but across every archive of the
	// install (neighbours included) and with the game's search-folder order as
	// the priority: several archives carry a tattoo.cso / WeaponPaint_Texture.csv,
	// and the first one found is often a much smaller outdated table.
	FoundEntry FindGameTable(const QString &gamePath) const;
	// Lookup results (misses included) keyed by lowercase path; must be
	// cleared whenever any archive list changes.
	mutable std::map<QString, FoundEntry> findCache_;
	void ResolveExternalTextures(const std::shared_ptr<cso_gui::StudioModel> &model);
	// Reads the model JSON next to the model (or models/<name>.json in the
	// game folders) and loads its "bindSpr" sprites for ModelViewWidget.
	// `scrolls` receives the "uvScroll" entries of the same JSON.
	std::vector<cso_gui::ModelViewWidget::BoundSprite> LoadModelBoundSprites(
		const FoundEntry &modelRef, size_t textureCount,
		std::vector<cso_gui::ModelViewWidget::TextureScroll> &scrolls);
	// Finds a sprite or part model a model uses, by game path. `nextTo`, if
	// valid, is the model itself: its archive and folder are tried first.
	FoundEntry FindModelAsset(const QString &gamePath, const FoundEntry &nextTo);
	// Second models a weapon is assembled from (v_linkattacksg_parts.mdl) and
	// the sprites of the model's events and weapon effects. Fill
	// missingEffectSprites_ / missingParts_.
	std::vector<cso_gui::ModelViewWidget::Part> LoadModelParts(
		const FoundEntry &modelRef, const QJsonObject &weaponData);
	cso_gui::SpriteLoader MakeSpriteLoader();
	// The decoded sprite of an archive entry, from the cache when a model shown
	// earlier used it. Throws like FoundEntry::extract / LoadSpriteImage.
	std::shared_ptr<const cso_gui::SpriteImage> LoadSpriteCached(const FoundEntry &entry);
	// Applies textures from the remembered folder (if any) to textures that
	// are still unresolved. Called automatically for every opened model so
	// the folder doesn't have to be re-picked per model.
	void ApplyRememberedTextureFolder(const std::shared_ptr<cso_gui::StudioModel> &model);
	// Binds unresolved external textures of `model` from a pre-scanned file
	// listing. Returns how many textures were loaded.
	int ResolveTexturesFromFolderFiles(const std::shared_ptr<cso_gui::StudioModel> &model,
		const QStringList &files);
	void ShowSprite(const FoundEntry &ref, const std::vector<uint8_t> &data);
	void StopSpritePlayback();
	void UpdateSpriteFrameDisplay();
	void ShowWadLumpPreview(int wadArchiveIndex, int wadEntryIndex);
	void ShowWadLumpProperties(const cso_gui::WadEntry &lump, const QString &note);
	void ShowGenericProperties(const QList<QPair<QString, QString>> &rows);
	void ShowProperties(const cso_pak::PakArchive::Entry &entry, const QString &note = QString());
	void ShowNarProperties(const cso_pak::NarArchive::Entry &entry, const QString &note = QString());
	void ShowEntryProperties(const FoundEntry &ref, const QString &note = QString());
	void UpdateImageDisplay();

	void ExtractOneWithDialog(const FoundEntry &ref);
	void ExtractIndicesToDirectory(const std::vector<PakTreeModel::ResolvedRef> &refs,
		const QString &destRoot, bool decodeCso = false);
	std::vector<PakTreeModel::ResolvedRef> CollectSelectedRefs() const;

	// Converts the selected 2026 .mdl entries to the classic v10 layout (what
	// the stock GoldSrc/Steam client reads) and writes them, with their
	// compatible "<model name><N>.seq" companions, to a chosen folder.
	void ConvertSelectedModelsToV10(const std::vector<PakTreeModel::ResolvedRef> &refs);
	FoundEntry EntryForRef(const PakTreeModel::ResolvedRef &ref) const;
	// "<model dir>/<model name><N>.seq" companion entries for `modelRef`,
	// group number N -> entry. The model's own archive is searched first,
	// then the other loaded ones (and the neighbours when that option is on).
	// Empty when the model path is unusable or nothing matches.
	std::map<int, FoundEntry> FindSequenceCompanions(const FoundEntry &modelRef);

	static QString ExtensionOf(const cso_pak::PakArchive::Entry &entry);
	static QString ExtensionOf(const cso_pak::NarArchive::Entry &entry);
	static bool LooksLikeText(const std::vector<uint8_t> &data);
	static QString DecodeText(const std::vector<uint8_t> &data);
	static QString DecodeModelText(const std::string &text);
	static QString FormatSize(uint64_t bytes);
	static QString FormatTypeFlags(uint32_t type);
	static QString FormatDuration(qint64 milliseconds);
	// Returns a cleaned, root-relative path with no ".." components, or an
	// empty string if the entry path can't be made safe.
	static QString SanitizedRelativePath(const std::u16string &entryPath);
	static QString SanitizedRelativePath(const std::string &entryPath);

	std::vector<std::unique_ptr<cso_pak::PakArchive>> archives_;
	// Archive index (into archives_) the currently previewed model came
	// from. Texture lookup prefers this archive first, then the rest.
	int currentModelPakIndex_ = -1;
	// Same for .nar archives (see currentModelPakIndex_).
	int currentModelNarIndex_ = -1;
	// Texture folder picked via "Load textures from folder". Remembered
	// (including across restarts via QSettings) and auto-applied to every
	// subsequently opened model with unresolved textures.
	QString textureFolder_;
	PakTreeModel *model_ = nullptr;

	QTreeView *treeView_ = nullptr;
	QStackedWidget *stack_ = nullptr;

	// File-name search: toolbar edit + flat results dock. Hits store the
	// concrete archive entry (and its tree indices) so a result can be
	// previewed without depending on the tree's hierarchy.
	QLineEdit *searchEdit_ = nullptr;
	QDockWidget *searchDock_ = nullptr;
	QTableWidget *searchResults_ = nullptr;
	std::vector<SearchHit> searchHits_;

	QLabel *placeholderPage_ = nullptr;

	QPlainTextEdit *textPage_ = nullptr;

	QWidget *imagePageContainer_ = nullptr;
	QScrollArea *imageScrollArea_ = nullptr;
	QLabel *imageLabel_ = nullptr;
	QCheckBox *fitToWindowCheck_ = nullptr;
	QImage currentImage_;

	QTableWidget *csvPage_ = nullptr;
	QTableWidget *propertiesPage_ = nullptr;

	QWidget *mediaPageContainer_ = nullptr;
	QVideoWidget *videoWidget_ = nullptr;
	QMediaPlayer *mediaPlayer_ = nullptr;
	QAudioOutput *audioOutput_ = nullptr;
	QPushButton *playPauseButton_ = nullptr;
	QSlider *mediaPositionSlider_ = nullptr;
	QLabel *mediaTimeLabel_ = nullptr;
	QLabel *mediaFileLabel_ = nullptr;
	std::unique_ptr<QTemporaryFile> tempMediaFile_;
	bool mediaSliderBeingDragged_ = false;

	QAction *extractAllAction_ = nullptr;
	QMenu *recentFilesMenu_ = nullptr;
	static constexpr int kMaxRecentFiles = 10;
	QAction *extractSelectedAction_ = nullptr;
	QAction *extractSelectedDecodedAction_ = nullptr;

	QWidget *modelPageContainer_ = nullptr;
	cso_gui::ModelViewWidget *modelView_ = nullptr;
	QWidget *modelControlsContainer_ = nullptr;  // rebuilt on every model load
	QWidget *modelCameraBox_ = nullptr;
	QComboBox *modelCameraCombo_ = nullptr;
	QDoubleSpinBox *modelFovSpin_ = nullptr;
	std::shared_ptr<cso_gui::StudioModel> currentModel_;
	QString modelScreenshotBase_;  // suggested screenshot name (file name without extension)
	// Parallel to currentModel_->Textures(): archive path a texture was
	// resolved from (empty = still embedded/unresolved). Rebuilt fresh by
	// ResolveExternalTextures every time a new .mdl loads.
	std::vector<QString> externalTextureSources_;

	// Weapon paint / character hand reskinning (CSO tables from the archives).
	cso_skins::SkinTables skinTables_;
	int selectedPaintId_ = 0;                 // 0 = model's own textures
	QString selectedHandsResource_;           // empty = model's own textures
	// Untouched textures of the currently displayed model, saved before any
	// paint/hand swap so "None" can restore flags/size as well as the image.
	std::vector<cso_gui::StudioModel::Texture> originalTextures_;
	// Texture indices changed by the previous ApplyReskin, and whether it
	// installed UV-size overrides. Only those need restoring; when nothing
	// was changed the renderer does not need to rebuild its GPU data.
	std::vector<int> reskinModifiedTextures_;
	bool reskinUvApplied_ = false;
	QGroupBox *reskinBox_ = nullptr;
	QComboBox *reskinPaintCombo_ = nullptr;
	QComboBox *reskinHandsCombo_ = nullptr;
	// Report about applied paints/hands. Shown as a hover tooltip on the
	// reskin panel instead of a label that would push the other controls down.
	QString reskinInfoText_;
	void UpdateReskinTooltip();

	// The "hands" bodypart of a view model: submodel index -> hand gender
	// (0 = male, 1 = female), detected from the hand texture each uses.
	int handBodyPart_ = -1;
	QComboBox *handBodyCombo_ = nullptr;
	std::map<int, int> handSubGender_;

	QComboBox *modelSkinCombo_ = nullptr;
	QComboBox *modelSequenceCombo_ = nullptr;
	QComboBox *modelTextureCombo_ = nullptr;
	QLabel *modelTexturePreview_ = nullptr;
	QLabel *modelTextureInfoLabel_ = nullptr;
	QCheckBox *modelForceAdditiveCheck_ = nullptr;
	QSlider *modelFrameSlider_ = nullptr;
	QLabel *modelFrameLabel_ = nullptr;
	// Parts of the current model, for the side panel.
	struct ModelPartControl
	{
		QString name;
		QStringList states;
		int state = 0;           // == states.size(): hidden
		std::shared_ptr<cso_gui::StudioModel> model;
	};
	std::vector<ModelPartControl> modelParts_;
	QStringList missingParts_;
	QStringList missingEffectSprites_;
	// Decoded sprites of the models shown lately, newest first: weapons share
	// many of them, and reading and unpacking one is most of the time it takes
	// to open a model. Keyed by the archive entry, so LoadPaks empties it.
	struct CachedSprite
	{
		const void *entry = nullptr;
		std::shared_ptr<const cso_gui::SpriteImage> image;
		qsizetype bytes = 0;
	};
	std::list<CachedSprite> spriteCache_;
	std::unordered_map<const void *, std::list<CachedSprite>::iterator> spriteCacheIndex_;
	qsizetype spriteCacheBytes_ = 0;
	bool modelHasEffects_ = false;
	// "Effect sprites" checkbox, persisted across restarts.
	bool showModelEffects_ = true;
	int modelAnimationLoops_ = 0;  // times playback has gone round
	QPushButton *modelPlayButton_ = nullptr;
	QCheckBox *modelWireframeCheck_ = nullptr;
		QTimer *modelAnimTimer_ = nullptr;
		QElapsedTimer modelAnimationClock_;
		float modelAnimationStartFrame_ = 0.0f;
	QSlider *lightYawSlider_ = nullptr;
	QSlider *lightPitchSlider_ = nullptr;

	QWidget *spritePageContainer_ = nullptr;
	QLabel *spriteImageLabel_ = nullptr;
	QScrollArea *spriteScrollArea_ = nullptr;
	QCheckBox *spriteFitToWindowCheck_ = nullptr;
	QSlider *spriteFrameSlider_ = nullptr;
	QLabel *spriteFrameLabel_ = nullptr;
	QPushButton *spritePlayButton_ = nullptr;
	QTimer *spriteAnimTimer_ = nullptr;
	std::shared_ptr<cso_gui::SpriteImage> currentSprite_;

	QWidget *bspPageContainer_ = nullptr;
	cso_gui::BspViewWidget *bspView_ = nullptr;
	QLabel *bspInfoLabel_ = nullptr;
	QCheckBox *bspWireframeCheck_ = nullptr;
	std::shared_ptr<cso_gui::BspMap> currentBsp_;
	QString bspScreenshotBase_;
	// Neighbouring .pak files auto-opened while resolving BSP .wad textures
	// in single-pak mode, plus parsed .wad images. Session caches, cleared
	// whenever a new archive set is loaded.
	std::vector<std::unique_ptr<cso_pak::PakArchive>> neighborArchives_;
	std::map<QString, std::map<QString, QImage>> wadImageCache_;
	// Loaded .nar archives (Nexon archives: most CSO models live here, see
	// NarArchive) plus session neighbours. Searched by every BSP-placed
	// file lookup alongside the .pak lists above; the tree view still
	// shows .pak contents only.
	std::vector<std::unique_ptr<cso_pak::NarArchive>> narArchives_;
	QAction *verifyNarAction_ = nullptr;
	std::vector<std::unique_ptr<cso_pak::NarArchive>> neighborNarArchives_;
	// Parsed .mdl files placed on the current BSP map (keyed by lowercase
	// internal path), with external textures already resolved. Session
	// cache, cleared together with the .wad caches.
	std::map<QString, std::shared_ptr<cso_gui::StudioModel>> placedModelCache_;
	// Whether auto-loaded (not explicitly chosen) .nar archives are shown
	// in the tree. Off by default so opening paks doesn't flood the tree
	// with nar contents; resolution always uses every loaded archive either
	// way. Persisted across restarts.
	bool showAutoNar_ = false;
	// Whether external .seq animations are also searched in the .pak/.nar
	// files next to the loaded ones (opened lazily, see
	// EnsureNeighborArchivesLoaded). When off, only the archives that are
	// loaded right now are searched. Off by default (scanning hundreds of
	// archives delays opening a model). Persisted across restarts.
	bool searchNeighborSeq_ = false;
	// Whether the game's weapon-paint / tattoo tables and the images they
	// reference may be looked for in neighbouring archives. Neighbours are
	// opened hidden from the tree, once per archive set: when LoadSkinTables
	// cannot see the tables, or lazily when a paint/hand/model texture the
	// tables or model need is missing from the loaded archives (e.g. a single
	// pak opened with only its NARs auto-loaded).
	bool searchNeighborTables_ = true;
	// Set once the neighbour scan ran completely for the current archive
	// set; reset by LoadPaks together with neighborArchives_. A scan the user
	// cancelled stays retryable only on an explicit action.
	bool neighborArchivesScanned_ = false;
	bool neighborArchivesScanCanceled_ = false;
	// Set when a neighbour scan actually opened archives after the skin
	// tables were last loaded: the hand-table gender lists are derived from
	// the path index, so they must be recomputed before hands are applied.
	bool skinTablesNeedRefresh_ = false;
	QAction *searchNeighborSeqAction_ = nullptr;
	QAction *searchNeighborTablesAction_ = nullptr;
	// Summary of the external .seq animations merged into currentModel_
	// (empty when there are none) and the model's file name without
	// extension, which names them (<base><N>.seq).
	QString externalSeqInfo_;
	QString externalSeqBase_;
	// Canonical file paths of the auto-loaded (hidden unless shown) .nars.
	std::set<QString> autoNarPaths_;
	QAction *showAutoNarAction_ = nullptr;
};
