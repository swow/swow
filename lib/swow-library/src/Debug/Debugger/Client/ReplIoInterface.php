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

/** Terminal of the REPL: plain STDIN/STDOUT for `sdb repl`, Swow sockets inside the debugged process */
interface ReplIoInterface
{
    /**
     * Show the prompt and read one line; while waiting, events of $connection are passed to $onEvents.
     *
     * @param callable(array<int, array<string, mixed>>): void $onEvents
     * @return string|null null at end of input
     */
    public function readLine(string $prompt, ClientConnectionInterface $connection, callable $onEvents): ?string;

    public function write(string $text): void;

    public function isTty(): bool;
}
