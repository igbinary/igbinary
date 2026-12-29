--TEST--
Standalone binary strings retain the same encoding at the string16/string32 boundary
--FILE--
<?php
foreach ([65535, 65536, 65537, 1048576] as $len) {
    $s = substr(str_repeat("a\0\xffb", intdiv($len, 4) + 1), 0, $len);
    $header = $len <= 65535 ? pack('Cn', 0x12, $len) : pack('CN', 0x13, $len);
    $packed = igbinary_serialize($s);
    var_dump($packed === pack('N', 2) . $header . $s);
    var_dump(igbinary_unserialize($packed) === $s);
    var_dump(igbinary_unserialize(igbinary_serialize([$s, $s])) === [$s, $s]);
}
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
