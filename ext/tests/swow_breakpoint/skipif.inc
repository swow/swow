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
skip_if(!$status['available'], 'breakpoint engine is unavailable: ' . ($status['reason'] ?? ''));
