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

require __DIR__ . '/../../autoload.php';

use Swow\Channel;
use Swow\Coroutine;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerAgentConfig;
use Swow\Debug\Debugger\Transport\TcpTransport;
use Swow\Debug\Debugger\Transport\UnixSocketTransport;

use function Swow\Sync\waitAll;

if (filter_var(getenv('RUN_ON_EOF_STREAM'), FILTER_VALIDATE_BOOL)) {
    // a debugger reachable from other terminals: `php vendor/bin/sdb repl` (Unix socket)
    // or `php vendor/bin/sdb repl --tcp 127.0.0.1:33284` (loopback TCP)
    echo "> php vendor/bin/sdb repl --tcp 127.0.0.1:33284\n";
    DebuggerAgent::start(new DebuggerAgentConfig(
        transports: [new UnixSocketTransport(), new TcpTransport('127.0.0.1', 33284)],
    ));
} else {
    // a console on this process' own terminal
    DebuggerAgent::startWithTty();
}

for ($n = 1; $n <= 3; $n++) {
    Coroutine::run(static function () use ($n): void {
        $tip = "I am zombie {$n}";
        if (random_int(0, 1)) {
            Coroutine::yield();
        } else {
            (new Channel())->pop();
        }
        unset($tip);
    });
}
for ($n = 1; $n < 10; $n++) {
    Coroutine::run(static function () use ($n): void {
        $count = 1;
        while ($count) {
            $c = static function () use ($n, &$count): void {
                $tip = 'I am C';
                usleep($n * 111111);
                unset($tip);
            };
            $b = static function () use ($c): void {
                $tip = 'I am B';
                $c();
                unset($tip);
            };
            $a = static function () use ($b): void {
                $tip = 'I am A';
                $b();
                unset($tip);
            };
            $a();
            $count++;
        }
    });
}

waitAll();
