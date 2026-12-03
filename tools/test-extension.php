#!/usr/bin/env php
<?php

/**
 * This file is part of Swow
 *
 * @link    https://github.com/swow/swow
 * @contact twosee <twosee@php.net>
 *
 * For the full copyright and license information,
 * please view the LICENSE file that was distributed with this source code
 */

declare(strict_types=1);

use function Swow\Utils\br;
use function Swow\Utils\error;
use function Swow\Utils\httpDownload;
use function Swow\Utils\notice;
use function Swow\Utils\passthru;
use function Swow\Utils\warn;

require __DIR__ . '/autoload.php';

$workspace = dirname(__DIR__) . '/ext';

$runTestsPath = "{$workspace}/run-tests.php";
if (!file_exists($runTestsPath)) {
    try {
        httpDownload('https://raw.githubusercontent.com/php/php-src/master/run-tests.php', $runTestsPath);
    } catch (RuntimeException $exception) {
        error($exception->getMessage());
    }
}
$runTestsXPath = "{$workspace}/run-tests-x.php";
if (!file_exists($runTestsXPath)) {
    $runTestsContents = file_get_contents($runTestsPath);
    $runTestsContents = str_replace(
        '[\'Zend\', \'tests\', \'ext\', \'sapi\']',
        '[\'ext/tests\']',
        $runTestsContents,
    );
    $runTestsContents = str_replace(
        <<<'PHP'
    if (!$passed && !$retried && $retriable && error_may_be_retried($output)) {
        $retried = true;
        goto retry;
    }
PHP,
        <<<'PHP'
    if (!$passed && $retriable && (error_may_be_retried($output) || str_contains($tested_file, 'watchdog')) && ($retried === false ? $retried = 1 : $retried++) < 3 ) {
        sleep($retried);
        goto retry;
    }
PHP,
        $runTestsContents,
    );
    // A hung test must still hit the per-test timeout and must not outlive it:
    // | Defect in upstream system_with_timeout()                     | Fix                                   |
    // | stderr is readable but the loop blocks in a read of stdout   | read only ready pipes (same fix as    |
    // |                                                              | .github/workflows/php-src-runner-timeout.patch) |
    // | Windows wraps tests in `start /b /wait`, so terminating the  | end the whole process tree            |
    // | shell leaves php.exe holding the test files and the pipes    |                                       |
    // Without these a hung watchdog test on Windows made the retry fail with "Permission denied" and then
    // blocked the whole step until the job was cancelled.
    $timeoutFixes = [
        <<<'PHP'
            if ($captureStdOut) {
                $line = fread($pipes[1], 8192);
            } elseif ($captureStdErr) {
                $line = fread($pipes[2], 8192);
            } else {
                $line = '';
            }
            if (strlen($line) == 0) {
                /* EOF */
                break;
            }
PHP => <<<'PHP'
            if ($captureStdOut && isset($r[1])) {
                $line = fread($pipes[1], 8192);
            } elseif ($captureStdErr && isset($r[2])) {
                $line = fread($pipes[2], 8192);
                // Callers merge captured stderr into stdout; preserve stdout-priority capture.
                if ($captureStdOut && strlen($line) != 0) {
                    continue;
                }
            } else {
                $line = '';
            }
            if (strlen($line) == 0) {
                /* EOF on one pipe must not cause a blocking read of another. */
                foreach ($r as $key => $pipe) {
                    if (feof($pipe)) {
                        unset($pipes[$key]);
                    }
                }
                if (!$pipes) {
                    break;
                }
                continue;
            }
PHP,
        <<<'PHP'
            proc_terminate($proc, 9);
            return $data;
PHP => <<<'PHP'
            if (IS_WINDOWS) {
                exec('taskkill /T /F /PID ' . proc_get_status($proc)['pid'] . ' >NUL 2>&1');
            }
            proc_terminate($proc, 9);
            return $data;
PHP,
    ];
    // The downloaded run-tests.php has LF line endings, but a Windows checkout (core.autocrlf)
    // gives the heredocs above CRLF, so compare both with LF; otherwise no fix applies there.
    $runTestsContents = str_replace("\r\n", "\n", $runTestsContents);
    foreach ($timeoutFixes as $search => $replace) {
        $search = str_replace("\r\n", "\n", $search);
        $replace = str_replace("\r\n", "\n", $replace);
        $runTestsContents = str_replace($search, $replace, $runTestsContents, $count);
        if ($count !== 1) {
            warn('run-tests.php changed upstream, a hung test may not be stopped by its timeout; update tools/test-extension.php');
        }
    }
    file_put_contents($runTestsXPath, $runTestsContents);
}

if ('Windows' === PHP_OS_FAMILY) {
    // No need to set nolimit on Windows
    $shell = 'CMD /C';
    $cmd = PHP_BINARY;
} else {
    $shell = 'sh -c';
    $NOLIMIT = 8192;
    $cmd = "{ ulimit -n {$NOLIMIT} || echo 'Cannot set nolimit to {$NOLIMIT}, some tests may fail.' ; } && NO_INTERACTION=1 " . PHP_BINARY;
}

if (!extension_loaded(Swow::class)) {
    $status = passthru("{$shell} \"{$cmd} -d extension=swow --ri swow\"");
    br();
    if ($status !== 0) {
        warn('Failed load Swow extension, have you installed Swow (i.e. run composer build-extension)?');
        exit($status);
    }
    $enableSwow = ['-d', 'extension=swow'];
} else {
    $enableSwow = [];
}
if (PHP_OS_FAMILY === 'Windows') {
    // run-tests.php workers are reliable on Windows (CI runs php-src PHPT with -j there),
    // and serial runs under OpenCppCoverage spend most of their time attaching to each process.
    $cpuCount = (int) getenv('NUMBER_OF_PROCESSORS');
    if ($cpuCount <= 0) {
        $cpuCount = 4;
    }
} else {
    // TODO: use Swow\Cpu module
    $cpuCount = (int) shell_exec("{$workspace}/deps/libcat/tools/cpu_count.sh");
    if ($cpuCount <= 0) {
        $cpuCount = 4;
    }
}
$options = [
    '-n', $runTestsXPath,
    '-P', ...$enableSwow,
    '--show-diff',
    '--show-slow', '3000',
    '--set-timeout', '30',
    '--color',
    "-j{$cpuCount}",
];
$options = implode(' ', $options);
$userArgs = array_slice($argv, 1);
$userArgs = array_map('trim', $userArgs);
$userArgs = array_map('escapeshellarg', $userArgs);
$userArgs = escapeshellarg(implode(' ', $userArgs));

notice('Start testing Swow');
/*
 * Workaround for GitHub actions strange failures on Windows release builds,
 * we haven't found the reason why the program suddenly exited with 0,
 * but after we set default_socket_timeout to 300, it works.
 * We have tried:
 * `php -d extension=swow -d default_socket_timeout=1 -r "passthru('sleep 999');"`
 * or without swow, but results show that Swow has no effect on this...
 */
ini_set('default_socket_timeout', '300');
exit(passthru("{$shell} \"{$cmd} {$options} \"{$userArgs}"));
