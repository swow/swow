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

namespace Swow\Debug\Debugger\Agent;

use Swow\Debug\Debugger\DebuggerAgent;
use Throwable;

use function fwrite;
use function getmypid;
use function method_exists;
use function microtime;

use const STDERR;

/**
 * Audit trail of what sessions did.
 *
 * One JSON line per record on STDERR ("type": "swow.sdb.audit"), which container log
 * collectors already ship; optionally also an info() call on a PSR-3 logger.
 * Recorded: agent start/stop, session open/close (with per-method counts), elevations,
 * every inspect/control call with its parameters (expressions included), automatic resumes.
 * Never recorded: variable values and evaluation results, so business data does not end up in logs.
 *
 * The client user is whatever the client reported; inside a container the real identity
 * comes from the Kubernetes API server's exec audit log, matched by time and Pod.
 */
final class AuditLogger
{
    public function __construct(private bool $enabled, private ?object $logger = null)
    {
    }

    /** @param array<string, mixed> $fields */
    public function log(string $event, array $fields = []): void
    {
        if (!$this->enabled) {
            return;
        }
        $record = ['type' => 'swow.sdb.audit', 'time' => microtime(true), 'pid' => getmypid(), 'event' => $event] + $fields;
        try {
            fwrite(STDERR, DebuggerAgent::encode($record) . "\n");
        } catch (Throwable) {
        }
        if ($this->logger !== null && method_exists($this->logger, 'info')) {
            try {
                $this->logger->info("swow.sdb.audit {$event}", $record);
            } catch (Throwable) {
            }
        }
    }
}
