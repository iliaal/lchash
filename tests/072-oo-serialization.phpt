--TEST--
LcHash rejects serialization instead of silently losing its entries
--EXTENSIONS--
lchash
--FILE--
<?php
set_error_handler(function ($severity, $message) {
    throw new ErrorException($message, 0, $severity);
});
$lc = new LcHash(1);
$lc['key'] = 'value';
foreach ([$lc, new LcHash(1)] as $object) {
    try {
        serialize($object);
        echo "serialization accepted\n";
    } catch (Throwable $e) {
        echo "serialization rejected\n";
    }
}
foreach (['O:6:"LcHash":0:{}', 'C:6:"LcHash":0:{}'] as $data) {
    try {
        unserialize($data);
        echo "unserialization accepted\n";
    } catch (Throwable $e) {
        echo "unserialization rejected\n";
    }
}
var_dump($lc['key']);
?>
--EXPECT--
serialization rejected
serialization rejected
unserialization rejected
unserialization rejected
string(5) "value"
