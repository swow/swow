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

use function count;
use function explode;
use function file_exists;
use function file_get_contents;
use function function_exists;
use function getenv;
use function glob;
use function implode;
use function is_array;
use function is_string;
use function json_decode;
use function posix_kill;
use function rtrim;
use function sort;
use function substr;
use function sys_get_temp_dir;

/**
 * Finds agent endpoints: every `<pid>-<threadId>.json` in the SDB directory describes one execution unit,
 * reachable through the Unix socket next to it, or through the TCP address it records when there is no socket.
 *
 * A unit whose process is gone is reported as stale and skipped; the client never deletes files,
 * because a new process may be creating them at the same moment.
 */
final class Endpoints
{
    public const DIRECTORY_NAME = 'swow-sdb';

    public static function getDefaultDirectory(): string
    {
        $dir = getenv('SWOW_SDB_DIR');
        if (is_string($dir) && $dir !== '') {
            return $dir;
        }

        return rtrim(sys_get_temp_dir(), '/') . '/' . self::DIRECTORY_NAME;
    }

    /**
     * @return array<int, array<string, mixed>> each unit's metadata plus address, alive
     */
    public static function listUnits(?string $dir = null): array
    {
        $dir ??= self::getDefaultDirectory();
        $units = [];
        $files = glob(rtrim($dir, '/') . '/*.json') ?: [];
        sort($files);
        foreach ($files as $file) {
            $metadata = json_decode((string) @file_get_contents($file), true);
            if (!is_array($metadata) || !isset($metadata['pid'])) {
                continue;
            }
            // the record sits next to the Unix socket, or carries the TCP address where there is none (Windows)
            $socket = substr($file, 0, -5) . '.sock';
            $tcp = null;
            $hasUnix = false;
            foreach ((array) ($metadata['transports'] ?? []) as $transport) {
                $type = is_array($transport) ? ($transport['type'] ?? null) : null;
                if ($type === 'unix') {
                    $hasUnix = true;
                } elseif ($type === 'tcp' && $tcp === null && is_string($transport['address'] ?? null)) {
                    $tcp = $transport['address'];
                }
            }
            if ($hasUnix || $tcp === null) {
                $metadata['address'] = 'unix://' . $socket;
                $metadata['alive'] = file_exists($socket) && self::isProcessAlive((int) $metadata['pid']);
            } else {
                $metadata['address'] = 'tcp://' . $tcp;
                $metadata['alive'] = self::isProcessAlive((int) $metadata['pid']);
            }
            $units[] = $metadata;
        }

        return $units;
    }

    /**
     * Pick the address to connect to.
     *
     * | given                 | result                                          |
     * | --socket / --tcp      | that address                                    |
     * | --unit pid[:tid]      | the matching unit in the directory              |
     * | nothing, one unit     | that unit                                       |
     * | nothing, several      | error listing the units, ask for --unit         |
     */
    public static function resolve(?string $socket, ?string $tcp, ?string $unit, ?string $dir): string
    {
        if ($socket !== null) {
            return 'unix://' . $socket;
        }
        if ($tcp !== null) {
            return 'tcp://' . $tcp;
        }
        $units = [];
        foreach (self::listUnits($dir) as $item) {
            if ($item['alive']) {
                $units[] = $item;
            }
        }
        if ($unit !== null) {
            $parts = explode(':', $unit);
            foreach ($units as $item) {
                if ((int) $item['pid'] === (int) $parts[0] && (!isset($parts[1]) || (int) $item['threadId'] === (int) $parts[1])) {
                    return $item['address'];
                }
            }

            throw new ClientException("No running SDB unit {$unit} in " . ($dir ?? self::getDefaultDirectory()), 'UnitNotFound');
        }
        if (count($units) === 1) {
            return $units[0]['address'];
        }
        if ($units === []) {
            throw new ClientException('No running SDB unit in ' . ($dir ?? self::getDefaultDirectory()) . ' (is DebuggerAgent::start() called, or SWOW_SDB_DIR different?)', 'UnitNotFound');
        }
        $names = [];
        foreach ($units as $item) {
            $names[] = "{$item['pid']}:{$item['threadId']}";
        }

        throw new ClientException('Several SDB units are running (' . implode(', ', $names) . '), choose one with --unit <pid>[:<threadId>]', 'AmbiguousUnit');
    }

    private static function isProcessAlive(int $pid): bool
    {
        if (function_exists('posix_kill')) {
            return posix_kill($pid, 0);
        }
        if (file_exists('/proc')) {
            return file_exists("/proc/{$pid}");
        }

        // can not tell: let the connection attempt decide
        return true;
    }
}
