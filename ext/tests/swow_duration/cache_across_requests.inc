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

/* One request that fills the Time\Duration cache and lets a session save
 * handler build another Duration after the swow shutdown handlers ran. A
 * reference kept across that point would point into the freed request heap, so
 * the next request to use this worker must not see it. */

class SwowDurationLateHandler implements SessionHandlerInterface
{
    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        return true;
    }

    public function read(string $id): string|false
    {
        return '';
    }

    public function write(string $id, string $data): bool
    {
        /* runs after the swow shutdown handlers of this request */
        $GLOBALS['swow_duration_late'] = Time\Duration::fromSeconds(424242);
        return true;
    }

    public function destroy(string $id): bool
    {
        return true;
    }

    public function gc(int $max): int|false
    {
        return 0;
    }
}

session_set_save_handler(new SwowDurationLateHandler(), false);
session_start();
$_SESSION['a'] = 1;

$duration = Time\Duration::fromSeconds(424242);
echo 'value=' . $duration->seconds;
