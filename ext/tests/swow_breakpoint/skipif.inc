<?php
require __DIR__ . '/../include/skipif.php';
$status = Swow\Debug\Breakpoints::getStatus();
skip_if(!$status['available'], 'breakpoint engine is unavailable: ' . ($status['reason'] ?? ''));
