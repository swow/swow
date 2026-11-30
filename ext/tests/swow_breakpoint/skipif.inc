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
require __DIR__ . '/../include/skipif.php';
$status = Swow\Debug\Breakpoints::getStatus();
// tests that expect the JIT to block the engine set $allowJit
$jitOnly = ($allowJit ?? false) && str_contains($status['reason'] ?? '', 'JIT');
skip_if(!$status['available'] && !$jitOnly, 'breakpoint engine is unavailable: ' . ($status['reason'] ?? ''));
