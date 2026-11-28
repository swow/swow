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

namespace Swow\Debug\Debugger\Transport;

use Swow\Debug\Debugger\DebuggerAgent;

/**
 * A way clients reach the agent. Every transport speaks the same protocol:
 * JSON-RPC 2.0 with one JSON document per line.
 */
interface TransportInterface
{
    /** Start listening; connections are served by coroutines owned by the agent */
    public function start(DebuggerAgent $agent): void;

    /** Stop listening and close the endpoint (open connections are closed by the agent) */
    public function stop(): void;

    /**
     * Rebuild the endpoint in a forked child.
     *
     * The child inherits the listening descriptor of its parent; it must listen on its own endpoint
     * (a socket named after its pid, or another TCP port) so the two processes do not share one.
     */
    public function restartAfterFork(DebuggerAgent $agent): void;

    /** @return array{type: string, address: string} where clients connect, e.g. ["unix", "/tmp/swow-sdb/17-0.sock"] */
    public function describe(): array;
}
