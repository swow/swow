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

namespace Swow\Debug\Debugger\Client;

use function fflush;
use function fgets;
use function function_exists;
use function fwrite;
use function in_array;
use function is_resource;
use function posix_isatty;
use function rtrim;
use function stream_select;

use const STDIN;
use const STDOUT;

/**
 * STDIN/STDOUT of the `sdb` command. While waiting for input it also watches the agent
 * connection, so breakpoint hits and other events show up without pressing enter.
 */
final class StdioReplIo implements ReplIoInterface
{
    public function readLine(string $prompt, ClientConnectionInterface $connection, callable $onEvents): ?string
    {
        $this->write($prompt);
        while (true) {
            $read = [STDIN];
            $stream = $connection->getStream();
            if (is_resource($stream)) {
                $read[] = $stream;
            }
            $write = $except = null;
            if (@stream_select($read, $write, $except, 1) === false) {
                continue;
            }
            $events = $connection->takeEvents();
            if (is_resource($stream) && in_array($stream, $read, true)) {
                while (($event = $connection->waitEvent(0.05)) !== null) {
                    $events[] = $event;
                }
            }
            if ($events !== []) {
                $this->write("\n");
                $onEvents($events);
                $this->write($prompt);
            }
            foreach ($read as $ready) {
                if ($ready === STDIN) {
                    $line = fgets(STDIN);

                    return $line === false ? null : rtrim($line, "\r\n");
                }
            }
        }
    }

    public function write(string $text): void
    {
        fwrite(STDOUT, $text);
        fflush(STDOUT);
    }

    public function isTty(): bool
    {
        return function_exists('posix_isatty') && posix_isatty(STDIN) && posix_isatty(STDOUT);
    }
}
