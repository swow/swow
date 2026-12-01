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

namespace Swow\Debug\Debugger;

use Swow\Debug\Debugger\Transport\SocketTransport;
use Swow\Debug\Debugger\Transport\TcpTransport;
use Swow\Debug\Debugger\Transport\TransportInterface;
use Swow\Debug\Debugger\Transport\UnixSocketTransport;

use function explode;
use function getenv;
use function is_string;
use function str_starts_with;
use function strlen;
use function strrpos;
use function strtolower;
use function substr;
use function trim;

/**
 * Startup configuration of the debugger agent.
 *
 * Defaults fit daily debugging: every capability (control) over a Unix socket only.
 * Production narrows them by configuration, not by removing features:
 *
 * ```php
 * // local development, everything enabled, Unix socket only
 * // (where there are no Unix sockets, e.g. Windows: 127.0.0.1 on a port the system picks)
 * DebuggerAgent::start();
 *
 * // also reachable over the loopback interface (e.g. from `sdb repl --tcp 127.0.0.1:33284`)
 * DebuggerAgent::start(new DebuggerAgentConfig(
 *     transports: [new UnixSocketTransport(), new TcpTransport('127.0.0.1', 33284)],
 * ));
 *
 * // recommended for production: read-only, Unix socket only,
 * // so only people who can `kubectl exec` into the container can use it
 * DebuggerAgent::start(new DebuggerAgentConfig(
 *     level: DebuggerLevel::OBSERVE,
 *     transports: [new UnixSocketTransport()],
 * ));
 * ```
 *
 * Environment variables override the code (withEnvironment()), so a deployment can narrow
 * an agent started with defaults without a code change:
 *
 * | variable                     | example                            | overrides                 |
 * | SWOW_SDB                     | off, observe, inspect, control     | enabled / level           |
 * | SWOW_SDB_TRANSPORTS          | unix,tcp://127.0.0.1:33284         | transports                |
 * | SWOW_SDB_DIR                 | /tmp/swow-sdb                      | endpoint directory        |
 * | SWOW_SDB_REQUIRE_ELEVATION   | 1                                  | requireElevation          |
 * | SWOW_SDB_PAUSE_LEASE         | 60                                 | pauseLeaseSeconds         |
 *
 * The level ceiling can not be raised over the protocol at runtime:
 * the ceiling is the boundary the operator configured.
 *
 * Start a process meant for debugging with `opcache.optimization_level=0`. The opcache optimizer
 * removes stores to variables that are never read again and merges statements, so those variables
 * are missing from frame.variables and line breakpoints may not stop where the source says.
 * The agent reports it as a warning in initialize and snapshot.get; `sdb` prints it when it connects.
 */
class DebuggerAgentConfig
{
    public const DEFAULT_TCP_PORT = 33284;

    /** @var TransportInterface[] */
    public array $transports;

    /**
     * @param string $level ceiling of every session, see DebuggerLevel
     * @param bool $requireElevation when true, sessions start at observe and call session.elevate (with a reason and a TTL) to go up to the ceiling
     * @param TransportInterface[]|null $transports null means a Unix socket in the default directory,
     *                                              or loopback TCP on a system-picked port where there are no Unix sockets
     * @param int|null $pauseLeaseSeconds upper bound of how long a session may keep a coroutine paused, null means until the session ends
     * @param object|null $auditLogger optional PSR-3 logger (anything with an info(string, array) method), audit lines always go to STDERR when $audit is true
     * @param string[] $redactPatterns extra regular expressions matched against array keys and property names
     * @param string|null $role free-form role of this execution unit shown to clients, e.g. "http"
     * @param int|null $workerId worker number of this execution unit when there are several
     */
    public function __construct(
        public string $level = DebuggerLevel::CONTROL,
        public bool $requireElevation = false,
        ?array $transports = null,
        public int $maxSessions = 8,
        public int $maxMessageBytes = 8 * 1024 * 1024,
        public int $maxEventQueue = 1000,
        public ?int $pauseLeaseSeconds = null,
        public bool $audit = true,
        public ?object $auditLogger = null,
        public bool $redact = true,
        public array $redactPatterns = [],
        public ?string $role = null,
        public ?int $workerId = null,
        public bool $enabled = true,
    ) {
        DebuggerLevel::assertValid($level);
        $this->transports = $transports ?? self::defaultTransports();
    }

    /**
     * Apply the SWOW_SDB* environment variables on top of this configuration.
     *
     * @param array<string, string>|null $environment null means the process environment
     */
    public function withEnvironment(?array $environment = null): static
    {
        $get = static function (string $name) use ($environment): ?string {
            $value = $environment === null ? getenv($name) : ($environment[$name] ?? false);
            if (!is_string($value)) {
                return null;
            }
            $value = trim($value);

            return $value === '' ? null : $value;
        };
        $config = clone $this;
        $mode = $get('SWOW_SDB');
        if ($mode !== null) {
            $mode = strtolower($mode);
            if ($mode === 'off' || $mode === '0' || $mode === 'false') {
                $config->enabled = false;
            } else {
                $config->enabled = true;
                $config->level = DebuggerLevel::assertValid($mode);
            }
        }
        $dir = $get('SWOW_SDB_DIR');
        $transports = $get('SWOW_SDB_TRANSPORTS');
        if ($transports !== null) {
            $config->transports = static::parseTransports($transports, $dir);
        } elseif ($dir !== null) {
            foreach ($config->transports as $index => $transport) {
                if ($transport instanceof SocketTransport) {
                    $config->transports[$index] = $transport->withDirectory($dir);
                }
            }
        }
        $requireElevation = $get('SWOW_SDB_REQUIRE_ELEVATION');
        if ($requireElevation !== null) {
            $config->requireElevation = !($requireElevation === '0' || strtolower($requireElevation) === 'false');
        }
        $lease = $get('SWOW_SDB_PAUSE_LEASE');
        if ($lease !== null) {
            $config->pauseLeaseSeconds = (int) $lease > 0 ? (int) $lease : null;
        }

        return $config;
    }

    /**
     * | platform             | default transport                                         |
     * | Unix sockets exist   | Unix socket in the endpoint directory                     |
     * | no Unix sockets      | TCP on 127.0.0.1, port picked by the system, unit record  |
     * |                      | with the address in the endpoint directory (e.g. Windows) |
     *
     * @return TransportInterface[]
     */
    public static function defaultTransports(): array
    {
        return [UnixSocketTransport::isSupported() ? new UnixSocketTransport() : new TcpTransport('127.0.0.1', 0)];
    }

    /**
     * Parse "unix,unix:/dir,tcp://host:port" into transports.
     *
     * @return TransportInterface[]
     */
    public static function parseTransports(string $spec, ?string $defaultDir = null): array
    {
        $transports = [];
        foreach (explode(',', $spec) as $item) {
            $item = trim($item);
            if ($item === '') {
                continue;
            }
            if ($item === 'unix') {
                $transports[] = new UnixSocketTransport($defaultDir);
            } elseif (str_starts_with($item, 'unix:')) {
                $transports[] = new UnixSocketTransport(substr($item, strlen('unix:')));
            } elseif (str_starts_with($item, 'tcp://')) {
                $address = substr($item, strlen('tcp://'));
                $colon = strrpos($address, ':');
                if ($colon === false) {
                    $transports[] = new TcpTransport($address, static::DEFAULT_TCP_PORT, $defaultDir);
                } else {
                    $host = substr($address, 0, $colon);
                    if (str_starts_with($host, '[')) {
                        $host = substr($host, 1, -1);
                    }
                    $transports[] = new TcpTransport($host, (int) substr($address, $colon + 1), $defaultDir);
                }
            } else {
                throw new DebuggerException("Unknown SDB transport '{$item}', expected unix, unix:<dir> or tcp://<host>:<port>", DebuggerException::INVALID_PARAMS);
            }
        }

        return $transports;
    }
}
