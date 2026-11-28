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

namespace Swow\Debug\Debugger\Agent\Methods;

use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\Agent\SnapshotBuilder;
use Swow\Debug\Debugger\DebuggerLevel;

/** snapshot.get: the one call an AI needs to draw and explain the live service, see SnapshotBuilder */
final class SnapshotMethods extends AbstractMethods
{
    public function register(MethodRegistry $registry): void
    {
        $registry->register('snapshot.get', DebuggerLevel::OBSERVE, [$this, 'snapshotGet']);
    }

    /**
     * @param array<string, mixed> $params limits{coroutines, frames, resources, groups, edges, budgetMs}
     * @return array<string, mixed>
     */
    public function snapshotGet(Session $session, array $params): array
    {
        return (new SnapshotBuilder($this->agent, self::array($params, 'limits')))->build();
    }
}
