/** @fileoverview Subprocess checks for CLI option parsing, help, version, and exit codes. */
#include "cli-usage-smoke.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStringList>

namespace {
struct CliCase {
  QStringList arguments;
  int expectedExitCode = 0;
  QString expectedStdoutPrefix;
  QString expectedStdoutSubstring;
  QString expectedStderrSubstring;
  bool expectEmptyStderr = false;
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
  const int actualCode = process.exitCode();
  if (actualCode != check.expectedExitCode) {
    error = QStringLiteral("%1 %2 exited with %3, expected %4 (stdout=%5, stderr=%6)")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')))
                .arg(actualCode)
                .arg(check.expectedExitCode)
                .arg(stdoutText.trimmed(), stderrText.trimmed());
    return false;
  }
  if (!check.expectedStdoutPrefix.isEmpty() &&
      !stdoutText.startsWith(check.expectedStdoutPrefix)) {
    error = QStringLiteral("%1 %2 stdout \"%3\" did not start with \"%4\"")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')),
                     stdoutText.trimmed(), check.expectedStdoutPrefix);
    return false;
  }
  if (!check.expectedStdoutSubstring.isEmpty() &&
      !stdoutText.contains(check.expectedStdoutSubstring)) {
    error = QStringLiteral("%1 %2 stdout missing \"%3\"")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')),
                     check.expectedStdoutSubstring);
    return false;
  }
  if (!check.expectedStderrSubstring.isEmpty() &&
      !stderrText.contains(check.expectedStderrSubstring)) {
    error = QStringLiteral("%1 %2 stderr \"%3\" missing \"%4\"")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')),
                     stderrText.trimmed(), check.expectedStderrSubstring);
    return false;
  }
  if (check.expectEmptyStderr && !stderrText.isEmpty()) {
    error = QStringLiteral("%1 %2 wrote unexpected stderr: \"%3\"")
                .arg(binaryPath, check.arguments.join(QLatin1Char(' ')),
                     stderrText.trimmed());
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

  const CliCase cases[] = {
      {{QStringLiteral("--some-invalid-option")},
       2,
       {},
       {},
       QStringLiteral("omasnap: Unknown option 'some-invalid-option'."),
       false},
      {{QStringLiteral("--file")},
       2,
       {},
       {},
       QStringLiteral("omasnap: Missing value after '--file'."),
       false},
      {{QStringLiteral("--copy=foo")},
       2,
       {},
       {},
       QStringLiteral("omasnap: Unexpected value after '--copy'."),
       false},
      {{QStringLiteral("--help"), QStringLiteral("--some-invalid-option")},
       2,
       {},
       {},
       QStringLiteral("omasnap: Unknown option 'some-invalid-option'."),
       false},
      {{QStringLiteral("--help")},
       0,
       {},
       QStringLiteral("2 usage error"),
       {},
       true},
      {{QStringLiteral("-h")}, 0, {}, QStringLiteral("Usage:"), {}, true},
      {{QStringLiteral("--help-all")},
       0,
       {},
       QStringLiteral("--platform"),
       {},
       true},
      {{QStringLiteral("--version")}, 0, QStringLiteral("omasnap "), {}, {}, true},
      {{QStringLiteral("-v")}, 0, QStringLiteral("omasnap "), {}, {}, true},
      {{QStringLiteral("--help"), QStringLiteral("--version")},
       0,
       QStringLiteral("omasnap "),
       {},
       {},
       true},
      {{QStringLiteral("--editor"), QStringLiteral("bogus")},
       2,
       {},
       {},
       QStringLiteral("--editor takes window or overlay"),
       false},
      {{QStringLiteral("bogus-target")},
       2,
       {},
       {},
       QStringLiteral("Unknown capture target: bogus-target"),
       false},
  };

  for (const CliCase &check : cases) {
    if (!runCliCase(binaryPath, env, check, error))
      return false;
  }
  return true;
}
