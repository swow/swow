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
use Swow\Debug\Debugger\DebuggerException;
use Swow\Socket;
use Swow\Stream\EofStream;

use function chmod;
use function defined;
use function file_exists;
use function strlen;
use function umask;
use function unlink;

/**
 * Endpoint on the container file system: `<dir>/<pid>-<threadId>.sock`.
 *
 * Only whoever can run a process in the container (e.g. `kubectl exec`) reaches it:
 * the directory is 0700 and the socket 0600. An abstract-namespace socket is not used on purpose,
 * because every process sharing the network namespace (sidecars) could connect to it.
 * A `<pid>-<threadId>.json` file next to the socket describes the unit, so clients can list
 * units without connecting to each of them.
 */
class UnixSocketTransport extends SocketTransport
{
    public const MAX_PATH_LENGTH = 103;

    protected ?string $path = null;

    public function __construct(protected ?string $dir = null)
    {
    }

    /** Swow defines Socket::TYPE_UNIX only where libcat supports Unix domain sockets (not on Windows) */
    public static function isSupported(): bool
    {
        return defined(Socket::class . '::TYPE_UNIX');
    }

    public function getPath(): ?string
    {
        return $this->path;
    }

    protected function getTransportName(): string
    {
        return 'unix';
    }

    protected function listen(DebuggerAgent $agent): EofStream
    {
        if (!static::isSupported()) {
            throw new DebuggerException('SDB Unix socket transport is not supported on this platform, configure a TCP transport instead (e.g. SWOW_SDB_TRANSPORTS=tcp://127.0.0.1:0)');
        }
        $dir = $this->prepareDirectory();
        $unit = $agent->getUnit();
        $base = "{$dir}/{$unit['pid']}-{$unit['threadId']}";
        $path = "{$base}.sock";
        if (strlen($path) > static::MAX_PATH_LENGTH) {
            // sockaddr_un holds about 104 (macOS) to 108 (Linux) bytes
            throw new DebuggerException("SDB socket path {$path} is too long for a Unix socket, set SWOW_SDB_DIR to a shorter directory");
        }
        if (file_exists($path)) {
            // left behind by a previous process with the same pid
            @unlink($path);
        }
        $server = new EofStream("\n", Socket::TYPE_UNIX);
        $umask = umask(0077);
        try {
            $server->bind($path)->listen();
        } finally {
            umask($umask);
        }
        @chmod($path, 0600);
        $this->path = $path;
        $this->metadataPath = "{$base}.json";

        return $server;
    }

    protected function cleanup(): void
    {
        if ($this->path !== null) {
            @unlink($this->path);
            $this->path = null;
        }
        parent::cleanup();
    }

    public function restartAfterFork(DebuggerAgent $agent): void
    {
        // the parent keeps its own socket file and metadata, the child only forgets them
        $this->path = null;
        parent::restartAfterFork($agent);
    }

    public function describe(): array
    {
        return ['type' => 'unix', 'address' => $this->path ?? $this->getDirectory()];
    }
}
