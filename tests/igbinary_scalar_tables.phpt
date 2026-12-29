--TEST--
Unserialize standalone scalars with both version headers and retain input validation
--FILE--
<?php
foreach ([null, false, true, 255, -256, 65535, -65536, PHP_INT_MIN, PHP_INT_MAX, 0.25, ''] as $value) {
    $encoded = igbinary_serialize($value);
    foreach ([1, 2] as $version) {
        $data = pack('N', $version) . substr($encoded, 4);
        if (igbinary_unserialize($data, ['allowed_classes' => false]) !== $value) {
            echo "unexpected result\n";
        }
    }
}
$integer = igbinary_serialize(42);
var_dump(igbinary_unserialize(substr($integer, 0, -1)));
var_dump(igbinary_unserialize($integer . 'x'));
var_dump(igbinary_unserialize(igbinary_serialize(['abc', 'abc'])) === ['abc', 'abc']);
?>
--EXPECTF--
Warning: igbinary_unserialize_long: end-of-data in %s on line %d
NULL

Warning: igbinary_unserialize: received more data to unserialize than expected in %s on line %d
NULL
bool(true)
