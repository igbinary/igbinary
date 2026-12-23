--TEST--
igbinary_unserialize rejects a 64-bit integer that has less than 8 bytes of data, on 32-bit and 64-bit platforms
--FILE--
<?php
// Each warning is reported on the line of its input.
set_error_handler(function ($errno, $message) {
    echo ' [', $message, ']';
    return true;
});

$header = "\x00\x00\x00\x02";
$inputs = [
    'value' => $header,
    // array(1) { 0 => <64-bit integer> }
    'array value' => $header . "\x14\x01\x06\x00",
    // array(1) { <64-bit integer> => ... }
    'array key' => $header . "\x14\x01",
];
foreach ($inputs as $label => $prefix) {
    foreach (['long64p' => "\x20", 'long64n' => "\x21"] as $name => $type) {
        foreach ([0, 4, 7] as $bytes) {
            echo "$name as $label with $bytes of 8 bytes:";
            $result = igbinary_unserialize($prefix . $type . str_repeat("\x01", $bytes));
            echo ' ', var_export($result, true), "\n";
        }
    }
}
?>
--EXPECT--
long64p as value with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as value with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as value with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as value with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as value with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as value with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array value with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array value with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array value with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array value with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array value with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array value with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array key with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array key with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64p as array key with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array key with 0 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array key with 4 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
long64n as array key with 7 of 8 bytes: [igbinary_unserialize_long: end-of-data] NULL
