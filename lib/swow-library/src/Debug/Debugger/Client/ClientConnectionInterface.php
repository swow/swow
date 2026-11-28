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

/** A connection to one agent: over a socket (sdb) or inside the process (startWithTty) */
interface ClientConnectionInterface
{
    /**
     * Send a request and wait for its response; events received meanwhile are queued.
     *
     * @param array<string, mixed> $params
     * @throws ClientException on an error response
     */
    public function call(string $method, array $params = []): mixed;

    /**
     * Events received so far, oldest first.
     *
     * @return array<int, array<string, mixed>> each {topic, seq, time, data, dropped?}
     */
    public function takeEvents(): array;

    /**
     * Wait up to $timeout seconds for the next event.
     *
     * @return array<string, mixed>|null null on timeout
     */
    public function waitEvent(float $timeout): ?array;

    /** @return resource|null a stream that becomes readable when an event arrives, for select() */
    public function getStream(): mixed;

    public function close(): void;
}
