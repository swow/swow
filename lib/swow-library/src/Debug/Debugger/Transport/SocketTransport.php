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

use Swow\Coroutine;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;
use Swow\SocketException;
use Swow\Stream\EofStream;
use Throwable;

use function chmod;
use function file_put_contents;
use function getenv;
use function is_dir;
use function is_string;
use function json_encode;
use function mkdir;
use function rename;
use function rtrim;
use function sleep;
use function sys_get_temp_dir;
use function umask;
use function unlink;

use const JSON_PRETTY_PRINT;
use const JSON_UNESCAPED_SLASHES;

/**
 * Accept loop shared by the Unix socket and TCP transports.
 *
 * Each accepted connection is served by an AgentConnection; all coroutines
 * created here are registered as agent coroutines so they are hidden from
 * listings and can not be killed through the protocol.
 *
 * Both can also publish the unit record `<dir>/<pid>-<threadId>.json` that `sdb` lists units from.
 * The agent lets one transport write it: the Unix socket when there is one, otherwise the first TCP
 * endpoint (e.g. on Windows, which has no Unix sockets), so clients find the TCP address there.
 */
abstract class SocketTransport implements TransportInterface
{
    public const DIRECTORY_NAME = 'swow-sdb';

    protected ?EofStream $server = null;

    protected ?Coroutine $acceptCoroutine = null;

    protected ?string $metadataPath = null;

    /** null: SWOW_SDB_DIR, or swow-sdb in the system temporary directory */
    protected ?string $dir = null;

    abstract protected function listen(DebuggerAgent $agent): EofStream;

    abstract protected function getTransportName(): string;

    /** The endpoint directory, where the unit record (and the Unix socket) lives */
    public function getDirectory(): string
    {
        return $this->dir ?? static::getDefaultDirectory();
    }

    /** A copy using another endpoint directory (SWOW_SDB_DIR applied over the code) */
    public function withDirectory(?string $dir): static
    {
        $transport = clone $this;
        $transport->dir = $dir;

        return $transport;
    }

    public static function getDefaultDirectory(): string
    {
        $dir = getenv('SWOW_SDB_DIR');
        if (is_string($dir) && $dir !== '') {
            return $dir;
        }

        return rtrim(sys_get_temp_dir(), '/') . '/' . static::DIRECTORY_NAME;
    }

    /** Create the endpoint directory, readable by the owner only */
    protected function prepareDirectory(): string
    {
        $dir = $this->getDirectory();
        if (!is_dir($dir) && !@mkdir($dir, 0700, true) && !is_dir($dir)) {
            throw new DebuggerException("Unable to create SDB directory {$dir}");
        }
        // narrow a directory we created earlier with a looser umask; ignore directories owned by others
        @chmod($dir, 0700);

        return $dir;
    }

    /**
     * Write the unit description into the endpoint directory.
     *
     * @param array<string, mixed> $metadata
     */
    public function writeMetadata(DebuggerAgent $agent, array $metadata): void
    {
        if ($this->metadataPath === null) {
            $unit = $agent->getUnit();
            $this->metadataPath = "{$this->prepareDirectory()}/{$unit['pid']}-{$unit['threadId']}.json";
        }
        $temporary = $this->metadataPath . '.tmp';
        $umask = umask(0077);
        try {
            if (@file_put_contents($temporary, json_encode($metadata, JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES)) !== false) {
                @rename($temporary, $this->metadataPath);
            }
        } finally {
            umask($umask);
        }
    }

    public function start(DebuggerAgent $agent): void
    {
        $server = $this->listen($agent);
        $server->setMaxMessageLength($agent->getConfig()->maxMessageBytes);
        $this->server = $server;
        $transportName = $this->getTransportName();
        $this->acceptCoroutine = $agent->runCoroutine(static function () use ($agent, $server, $transportName): void {
            $errorCount = 0;
            while (true) {
                try {
                    $connection = $server->accept();
                } catch (SocketException $exception) {
                    if (!$server->isAvailable()) {
                        return;
                    }
                    // a burst of accept errors (e.g. EMFILE) should not spin, give up after many in a row
                    if (++$errorCount > 10) {
                        $agent->getAudit()->log('transport.error', ['transport' => $transportName, 'error' => $exception->getMessage()]);

                        return;
                    }
                    sleep(1);
                    continue;
                }
                $errorCount = 0;
                $agent->runCoroutine(static function () use ($agent, $connection, $transportName): void {
                    (new AgentConnection($agent, $connection, $transportName))->serve();
                });
            }
        });
    }

    public function stop(): void
    {
        $server = $this->server;
        $this->server = null;
        $acceptCoroutine = $this->acceptCoroutine;
        $this->acceptCoroutine = null;
        if ($acceptCoroutine !== null && $acceptCoroutine->isExecuting() && $acceptCoroutine !== Coroutine::getCurrent()) {
            try {
                $acceptCoroutine->kill();
            } catch (Throwable) {
            }
        }
        if ($server !== null) {
            try {
                $server->close();
            } catch (Throwable) {
            }
        }
        $this->cleanup();
    }

    public function restartAfterFork(DebuggerAgent $agent): void
    {
        // the inherited descriptor and record still belong to the parent's endpoint: close it without unlinking anything
        $this->metadataPath = null;
        $server = $this->server;
        $this->server = null;
        $this->acceptCoroutine = null;
        if ($server !== null) {
            try {
                $server->close();
            } catch (Throwable) {
            }
        }
        $this->start($agent);
    }

    /** Remove files the endpoint owns */
    protected function cleanup(): void
    {
        if ($this->metadataPath !== null) {
            @unlink($this->metadataPath);
            $this->metadataPath = null;
        }
    }
}
