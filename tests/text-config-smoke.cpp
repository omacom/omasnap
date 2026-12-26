/** @fileoverview Tests INI [text] defaults and editor initialization. */
#include "text-config-smoke.hpp"

#include "capture.hpp"
#include "editor.hpp"
#include "output-config.hpp"
#include "text-config.hpp"

#include <QApplication>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontInfo>
#include <QImage>
#include <QPoint>
#include <QPointF>
#include <QRectF>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest/QTest>
#include <QtTest/qtestkeyboard.h>
#include <QtTest/qtestmouse.h>

#include <iterator>

namespace {

bool writeFile(const QString &path, const QByteArray &contents) {
  QFile file(path);
  return file.open(QIODevice::WriteOnly) &&
         file.write(contents) == contents.size();
}

} // namespace

bool runTextConfigSmoke(QApplication &application, QString &error) {
  QTemporaryDir dir;
  if (!dir.isValid()) {
    error = QStringLiteral("could not create temporary directory");
    return false;
  }

  // Empty path and missing file -> built-in defaults.
  const TextConfig emptyPath = loadTextConfig(QString());
  const TextConfig missing =
      loadTextConfig(dir.filePath(QStringLiteral("absent.conf")));
  if (emptyPath.defaultFont != TextFont::Neucha ||
      emptyPath.defaultStyle != TextBackground::Pill ||
      missing.defaultFont != TextFont::Neucha ||
      missing.defaultStyle != TextBackground::Pill) {
    error = QStringLiteral("missing text config did not return defaults");
    return false;
  }

  // Missing [text] section and blank values -> built-in defaults.
  const QString noSection = dir.filePath(QStringLiteral("no-section.conf"));
  if (!writeFile(noSection, "[colors]\ncustom = #ff375f\n")) {
    error = QStringLiteral("could not write no-section config");
    return false;
  }
  const TextConfig withoutSection = loadTextConfig(noSection);
  if (withoutSection.defaultFont != TextFont::Neucha ||
      withoutSection.defaultStyle != TextBackground::Pill) {
    error = QStringLiteral("missing [text] section did not return defaults");
    return false;
  }

  const QString blankValues = dir.filePath(QStringLiteral("blank.conf"));
  if (!writeFile(blankValues, "[text]\nfont =   \nstyle =   \n")) {
    error = QStringLiteral("could not write blank config");
    return false;
  }
  const TextConfig blank = loadTextConfig(blankValues);
  if (blank.defaultFont != TextFont::Neucha ||
      blank.defaultStyle != TextBackground::Pill) {
    error = QStringLiteral("blank [text] values did not return defaults");
    return false;
  }

  // All valid font values, case-insensitively with surrounding whitespace.
  struct FontCase {
    const char *raw;
    TextFont expected;
  };
  const FontCase fontCases[] = {
      {"neucha", TextFont::Neucha},
      {"  NEUCHA  ", TextFont::Neucha},
      {"jetbrains-mono", TextFont::JetBrainsMono},
      {"  JetBrains-Mono  ", TextFont::JetBrainsMono},
      {"jetbrainsmono", TextFont::JetBrainsMono},
      {"inter", TextFont::InterDisplay},
      {"  \"INTER\"  ", TextFont::InterDisplay},
      {"inter-display", TextFont::InterDisplay},
      {"  Inter-Display  ", TextFont::InterDisplay},
  };
  for (int index = 0; index < static_cast<int>(std::size(fontCases)); ++index) {
    const QString path =
        dir.filePath(QStringLiteral("font-%1.conf").arg(index));
    const QByteArray body =
        QByteArray("[text]\nfont = ") + fontCases[index].raw + "\n";
    if (!writeFile(path, body)) {
      error = QStringLiteral("could not write font test config");
      return false;
    }
    const TextConfig loaded = loadTextConfig(path);
    if (loaded.defaultFont != fontCases[index].expected ||
        loaded.defaultStyle != TextBackground::Pill) {
      error = QStringLiteral("font config case %1 parsed unexpectedly")
                  .arg(QString::fromLatin1(fontCases[index].raw));
      return false;
    }
  }

  // All valid style values, case-insensitively with whitespace and quotes.
  struct StyleCase {
    const char *raw;
    TextBackground expected;
  };
  const StyleCase styleCases[] = {
      {"pill", TextBackground::Pill},
      {"  PILL  ", TextBackground::Pill},
      {"plain", TextBackground::Plain},
      {"  Plain  ", TextBackground::Plain},
      {"outlined", TextBackground::Outline},
      {"  \"OUTLINED\"  ", TextBackground::Outline},
      {"outline", TextBackground::Outline},
      {"  Outline  ", TextBackground::Outline},
  };
  for (int index = 0; index < static_cast<int>(std::size(styleCases));
       ++index) {
    const QString path =
        dir.filePath(QStringLiteral("style-%1.conf").arg(index));
    const QByteArray body =
        QByteArray("[text]\nstyle = ") + styleCases[index].raw + "\n";
    if (!writeFile(path, body)) {
      error = QStringLiteral("could not write style test config");
      return false;
    }
    const TextConfig loaded = loadTextConfig(path);
    if (loaded.defaultFont != TextFont::Neucha ||
        loaded.defaultStyle != styleCases[index].expected) {
      error = QStringLiteral("style config case %1 parsed unexpectedly")
                  .arg(QString::fromLatin1(styleCases[index].raw));
      return false;
    }
  }

  // Commented example config with both keys set.
  const QString fullPath = dir.filePath(QStringLiteral("full.conf"));
  if (!writeFile(fullPath,
                 "[text]\n"
                 "# neucha (default), jetbrains-mono, inter\n"
                 "font = inter\n"
                 "# pill (default), plain, outlined\n"
                 "style = plain\n")) {
    error = QStringLiteral("could not write full text config");
    return false;
  }
  const TextConfig full = loadTextConfig(fullPath);
  if (full.defaultFont != TextFont::InterDisplay ||
      full.defaultStyle != TextBackground::Plain) {
    error = QStringLiteral("full [text] config was not parsed");
    return false;
  }

  // Unrecognized values fall back independently without breaking the other key.
  const QString badFontPath = dir.filePath(QStringLiteral("bad-font.conf"));
  if (!writeFile(badFontPath, "[text]\nfont = comic-sans\nstyle = plain\n")) {
    error = QStringLiteral("could not write bad-font config");
    return false;
  }
  const TextConfig badFont = loadTextConfig(badFontPath);
  if (badFont.defaultFont != TextFont::Neucha ||
      badFont.defaultStyle != TextBackground::Plain) {
    error = QStringLiteral("invalid font broke valid style in [text]");
    return false;
  }

  const QString badStylePath = dir.filePath(QStringLiteral("bad-style.conf"));
  if (!writeFile(badStylePath,
                 "[text]\nfont = jetbrains-mono\nstyle = glowing\n")) {
    error = QStringLiteral("could not write bad-style config");
    return false;
  }
  const TextConfig badStyle = loadTextConfig(badStylePath);
  if (badStyle.defaultFont != TextFont::JetBrainsMono ||
      badStyle.defaultStyle != TextBackground::Pill) {
    error = QStringLiteral("invalid style broke valid font in [text]");
    return false;
  }

  // Editor starts with configured font and style, places new text with them,
  // and Shift+T / T cycle from those configured defaults.
  const QByteArray oldConfigHome = qgetenv("XDG_CONFIG_HOME");
  const auto restoreConfigHome = qScopeGuard([&] {
    oldConfigHome.isNull() ? qunsetenv("XDG_CONFIG_HOME")
                           : qputenv("XDG_CONFIG_HOME", oldConfigHome);
  });
  qputenv("XDG_CONFIG_HOME", dir.path().toUtf8());
  const QString configPath = defaultConfigPath();
  if (!QDir().mkpath(QFileInfo(configPath).absolutePath()) ||
      !writeFile(configPath, "[text]\nfont = inter\nstyle = plain\n")) {
    error = QStringLiteral("could not write editor text config");
    return false;
  }

  CaptureData capture;
  capture.monitor.name = QStringLiteral("TEST");
  capture.monitor.geometry = {0, 0, 800, 600};
  capture.monitor.pixelSize = {800, 600};
  capture.monitor.scale = 1.0;
  capture.source = QImage(800, 600, QImage::Format_ARGB32_Premultiplied);
  capture.source.fill(QColor(QStringLiteral("#182030")));
  capture.previewSize = capture.source.size();

  const auto typeText = [&](CaptureEditor &target, const QPoint &at,
                            const QString &content) -> bool {
    QTest::mouseClick(&target, Qt::LeftButton, Qt::NoModifier, at);
    application.processEvents();
    QWidget *focus = QApplication::focusWidget();
    if (focus == nullptr || focus == &target)
      return false;
    QTest::keyClicks(focus, content);
    QTest::keyClick(focus, Qt::Key_Return, Qt::ControlModifier);
    application.processEvents();
    return true;
  };

  CaptureEditor editor(capture);
  editor.setSuppressSnapshots(true);
  editor.resize(800, 600);
  editor.show();
  application.processEvents();
  QTest::mousePress(&editor, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
  QTest::mouseMove(&editor, QPoint(700, 500), 20);
  QTest::mouseRelease(&editor, Qt::LeftButton, Qt::NoModifier,
                      QPoint(700, 500));
  application.processEvents();

  // First T arms Text with configured Inter Display and Plain style.
  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  if (editor.armedToolForTest() != CaptureEditor::Tool::Text ||
      !editor.statusForTest().contains(QStringLiteral("Inter Display"))) {
    error = QStringLiteral("editor did not start text tool with configured font");
    return false;
  }
  if (!typeText(editor,
                editor.annotationPointToWidgetForTest(QPointF(120, 120))
                    .toPoint(),
                QStringLiteral("Configured")) ||
      editor.currentAnnotationsForTest().size() != 1) {
    error = QStringLiteral("could not place configured text annotation");
    return false;
  }
  const Annotation &first = editor.currentAnnotationsForTest().at(0);
  if (first.kind != Annotation::Kind::Text ||
      first.textFont != TextFont::InterDisplay ||
      first.textBackground != TextBackground::Plain) {
    error = QStringLiteral(
        "new text annotation did not use configured font and style");
    return false;
  }

  // Shift+T cycles from Inter Display -> Neucha, T cycles from Plain -> Pill.
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("Neucha"))) {
    error = QStringLiteral("Shift+T did not cycle from Inter Display to Neucha");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("pill"))) {
    error = QStringLiteral("T did not cycle from plain to pill");
    return false;
  }
  if (!typeText(editor,
                editor.annotationPointToWidgetForTest(QPointF(120, 220))
                    .toPoint(),
                QStringLiteral("CycledOnce")) ||
      editor.currentAnnotationsForTest().size() != 2) {
    error = QStringLiteral("could not place first cycled text annotation");
    return false;
  }
  const Annotation &second = editor.currentAnnotationsForTest().at(1);
  if (second.textFont != TextFont::Neucha ||
      second.textBackground != TextBackground::Pill) {
    error = QStringLiteral(
        "first cycled text did not receive Neucha and Pill");
    return false;
  }

  // Next Shift+T -> JetBrains Mono, next T -> Outline.
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("JetBrains Mono"))) {
    error = QStringLiteral("Shift+T did not cycle Neucha to JetBrains Mono");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("outline"))) {
    error = QStringLiteral("T did not cycle pill to outline");
    return false;
  }
  if (!typeText(editor,
                editor.annotationPointToWidgetForTest(QPointF(120, 320))
                    .toPoint(),
                QStringLiteral("CycledTwice")) ||
      editor.currentAnnotationsForTest().size() != 3) {
    error = QStringLiteral("could not place second cycled text annotation");
    return false;
  }
  const Annotation &third = editor.currentAnnotationsForTest().at(2);
  if (third.textFont != TextFont::JetBrainsMono ||
      third.textBackground != TextBackground::Outline) {
    error = QStringLiteral(
        "second cycled text did not receive JetBrains Mono and Outline");
    return false;
  }

  // Full cycle wraps back to configured Inter Display and Plain.
  QTest::keyClick(&editor, Qt::Key_T, Qt::ShiftModifier);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("Inter Display"))) {
    error = QStringLiteral(
        "Shift+T did not wrap JetBrains Mono back to Inter Display");
    return false;
  }
  QTest::keyClick(&editor, Qt::Key_T);
  application.processEvents();
  if (!editor.statusForTest().contains(QStringLiteral("plain"))) {
    error = QStringLiteral("T did not wrap outline back to plain");
    return false;
  }
  editor.close();

  // Reopening an existing log preserves saved annotation font and style while
  // still using configured defaults for new annotations.
  Annotation saved;
  saved.id = 1;
  saved.kind = Annotation::Kind::Text;
  saved.start = {120, 160};
  saved.text = QStringLiteral("Saved");
  saved.color = QColor(QStringLiteral("#ff375f"));
  saved.size = 5.0;
  saved.textFont = TextFont::Neucha;
  saved.textBackground = TextBackground::Pill;

  Operation annotateOp;
  annotateOp.type = Operation::Type::Annotate;
  annotateOp.annotations = {saved};

  OperationLog existingLog;
  existingLog.ops = {annotateOp};
  existingLog.index = 1;
  existingLog.nextId = 2;

  CaptureEditor reopened(capture, CaptureEditor::CaptureMode::File,
                         QuickOutputMode::None, existingLog);
  reopened.resize(800, 600);
  reopened.show();
  application.processEvents();
  if (reopened.currentAnnotationsForTest().size() != 1 ||
      reopened.currentAnnotationsForTest().at(0).textFont != TextFont::Neucha ||
      reopened.currentAnnotationsForTest().at(0).textBackground !=
          TextBackground::Pill) {
    error = QStringLiteral(
        "configured defaults clobbered restored text annotation");
    return false;
  }

  const QPoint existingCenter =
      reopened
          .annotationPointToWidgetForTest(annotationTextBounds(saved).center())
          .toPoint();
  QTest::mouseDClick(&reopened, Qt::LeftButton, Qt::NoModifier, existingCenter);
  application.processEvents();
  QWidget *draft = QApplication::focusWidget();
  if (draft == nullptr || draft == &reopened ||
      QFontInfo(draft->font()).family() != QStringLiteral("Neucha")) {
    error = QStringLiteral(
        "re-editing saved text did not keep its own Neucha font");
    return false;
  }
  QTest::keyClick(draft, Qt::Key_Return, Qt::ControlModifier);
  application.processEvents();
  if (reopened.currentAnnotationsForTest().at(0).textFont != TextFont::Neucha ||
      reopened.currentAnnotationsForTest().at(0).textBackground !=
          TextBackground::Pill) {
    error = QStringLiteral(
        "committing re-edited text clobbered its saved font or style");
    return false;
  }

  QTest::mouseClick(&reopened, Qt::LeftButton, Qt::NoModifier,
                    reopened.annotationPointToWidgetForTest(QPointF(550, 400))
                        .toPoint());
  application.processEvents();
  QTest::keyClick(&reopened, Qt::Key_T);
  application.processEvents();
  if (!typeText(reopened,
                reopened.annotationPointToWidgetForTest(QPointF(380, 320))
                    .toPoint(),
                QStringLiteral("Fresh")) ||
      reopened.currentAnnotationsForTest().size() != 2) {
    error = QStringLiteral("could not place new text in reopened editor");
    return false;
  }
  const Annotation &fresh = reopened.currentAnnotationsForTest().at(1);
  if (fresh.textFont != TextFont::InterDisplay ||
      fresh.textBackground != TextBackground::Plain) {
    error = QStringLiteral(
        "new text in reopened editor did not use configured defaults");
    return false;
  }
  if (!reopened.waitForSnapshot()) {
    error = QStringLiteral("reopened editor snapshot failed");
    return false;
  }
  reopened.close();
  return true;
}
