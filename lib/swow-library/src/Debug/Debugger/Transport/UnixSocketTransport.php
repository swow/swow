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
use function file_put_contents;
use function getenv;
use function is_dir;
use function is_string;
use function json_encode;
use function mkdir;
use function rename;
use function rtrim;
use function strlen;
use function sys_get_temp_dir;
use function umask;
use function unlink;

use const JSON_PRETTY_PRINT;
use const JSON_UNESCAPED_SLASHES;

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
    public const DIRECTORY_NAME = 'swow-sdb';

    public const MAX_PATH_LENGTH = 103;

    protected ?string $path = null;

    protected ?string $metadataPath = null;

    public function __construct(protected ?string $dir = null)
    {
    }

    /** Swow defines Socket::TYPE_UNIX only where libcat supports Unix domain sockets (not on Windows) */
    public static function isSupported(): bool
    {
        return defined(Socket::class . '::TYPE_UNIX');
    }

    public static function getDefaultDirectory(): string
    {
        $dir = getenv('SWOW_SDB_DIR');
        if (is_string($dir) && $dir !== '') {
            return $dir;
        }

        return rtrim(sys_get_temp_dir(), '/') . '/' . static::DIRECTORY_NAME;
    }

    public function getDirectory(): string
    {
        return $this->dir ?? static::getDefaultDirectory();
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
        $dir = $this->getDirectory();
        if (!is_dir($dir) && !@mkdir($dir, 0700, true) && !is_dir($dir)) {
            throw new DebuggerException("Unable to create SDB directory {$dir}");
        }
        // narrow a directory we created earlier with a looser umask; ignore directories owned by others
        @chmod($dir, 0700);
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

    /**
     * Write the unit description next to the socket.
     *
     * @param array<string, mixed> $metadata
     */
    public function writeMetadata(array $metadata): void
    {
        if ($this->metadataPath === null) {
            return;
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

    protected function cleanup(): void
    {
        if ($this->path !== null) {
            @unlink($this->path);
            $this->path = null;
        }
        if ($this->metadataPath !== null) {
            @unlink($this->metadataPath);
            $this->metadataPath = null;
        }
    }

    public function restartAfterFork(DebuggerAgent $agent): void
    {
        // the parent keeps its own socket file and metadata, the child only forgets them
        $this->path = null;
        $this->metadataPath = null;
        parent::restartAfterFork($agent);
    }

    public function describe(): array
    {
        return ['type' => 'unix', 'address' => $this->path ?? $this->getDirectory()];
    }
}
