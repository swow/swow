--TEST--
swow_fs: touch with file:// scheme on a new file must apply 0666 masked by umask
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$file = sys_get_temp_dir() . '/swow_touch_mode_' . getmypid() . '_' . getRandomBytes(6);
@unlink($file);

$oldUmask = umask(0022);
try {
    Assert::true(touch('file://' . $file));
    clearstatcache(true, $file);
    Assert::true(is_file($file));
    Assert::true(is_writable($file));
    if (PHP_OS_FAMILY !== 'Windows') {
        Assert::same(fileperms($file) & 0777, 0644);
    }
    Assert::same(file_put_contents($file, 'ok'), 2);
    Assert::true(touch('file://' . $file, 1700000000));
    clearstatcache(true, $file);
    Assert::same(filemtime($file), 1700000000);
} finally {
    umask($oldUmask);
    @unlink($file);
}

echo "Done\n";
?>
--EXPECT--
Done
