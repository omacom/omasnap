/** @fileoverview Subprocess checks for CLI option parsing, help, version, and exit codes. */
#include "cli-usage-smoke.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>

namespace {
enum class Expect { UsageError, Help, Version };
struct CliCase {
  QStringList arguments;
  Expect expect;
  QString text;
};

bool runCliCase(const QString &binaryPath, const QProcessEnvironment &env,
                const CliCase &check, QString &error) {
  QProcess process;
  process.setProcessEnvironment(env);
  process.setProgram(binaryPath);
  process.setArguments(check.arguments);
  process.start();
  if (!process.waitForStarted(10000)) {
    error = QStringLiteral("Could not start %1 (%2): %3")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')),
                     process.errorString());
    return false;
  }
  if (!process.waitForFinished(10000)) {
    process.kill();
    process.waitForFinished(2000);
    error = QStringLiteral("Timed out waiting for %1 %2")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')));
    return false;
  }
  if (process.exitStatus() != QProcess::NormalExit) {
    error = QStringLiteral("%1 %2 crashed (exitStatus=%3)")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')))
                .arg(static_cast<int>(process.exitStatus()));
    return false;
  }

  const QString stdoutText = QString::fromLocal8Bit(process.readAllStandardOutput());
  const QString stderrText = QString::fromLocal8Bit(process.readAllStandardError());
  const bool usageError = check.expect == Expect::UsageError;
  const int code = usageError ? 2 : 0;
  const bool matches = usageError ? stderrText.contains(check.text)
      : stderrText.isEmpty() && (check.expect == Expect::Version
          ? stdoutText.startsWith(check.text) : stdoutText.contains(check.text));
  if (process.exitCode() != code || !matches) {
    error = QStringLiteral("%1 expected exit %2 and '%3', got %4 (stdout=%5, stderr=%6)")
                .arg(check.arguments.join(QLatin1Char(' '))).arg(code).arg(check.text)
                .arg(process.exitCode()).arg(stdoutText.trimmed(), stderrText.trimmed());
    return false;
  }
  return true;
}
} // namespace

bool runCliUsageSmoke(QString &error) {
  const QString binaryPath =
      QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("omasnap"));
  if (!QFileInfo::exists(binaryPath)) {
    error = QStringLiteral("Built omasnap binary not found at %1").arg(binaryPath);
    return false;
  }

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
  env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
  env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C.UTF-8"));
  env.remove(QStringLiteral("OMASNAP_PROFILE_STARTUP"));

  const CliCase cases[] = {
      {{"--some-invalid-option"}, Expect::UsageError, "omasnap: Unknown option 'some-invalid-option'."},
      {{"--file"}, Expect::UsageError, "omasnap: Missing value after '--file'."},
      {{"--copy=foo"}, Expect::UsageError, "omasnap: Unexpected value after '--copy'."},
      {{"--help", "--some-invalid-option"}, Expect::UsageError, "omasnap: Unknown option 'some-invalid-option'."},
      {{"--help"}, Expect::Help, "2 usage error"},
      {{"-h"}, Expect::Help, "Usage:"},
      {{"--help-all"}, Expect::Help, "--platform"},
      {{"--version"}, Expect::Version, "omasnap "},
      {{"-v"}, Expect::Version, "omasnap "},
      {{"--help", "--version"}, Expect::Version, "omasnap "},
      {{"--editor", "bogus"}, Expect::UsageError, "--editor takes window or overlay"},
      {{"bogus-target"}, Expect::UsageError, "Unknown capture target: bogus-target"},
  };

  for (const CliCase &check : cases) {
    if (!runCliCase(binaryPath, env, check, error))
      return false;
  }
  return true;
}
