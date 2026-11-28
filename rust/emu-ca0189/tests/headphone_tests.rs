use emu_ca0189::ffi::{
    emu_0204_headphone_source_decode, emu_0204_headphone_source_encode,
    emu_setup_get_0204_headphone_source, emu_setup_set_0204_headphone_source,
};
use emu_ca0189::protocol::{ControlSetup, HeadphoneSource0204, RateCode};

#[test]
fn headphone_write_matches_the_linux_0204_quirk() {
    let setup = ControlSetup::set_0204_headphone_source(14, 0);
    assert_eq!(setup.bm_request_type, 0x21);
    assert_eq!(setup.b_request, 0x01);
    assert_eq!(setup.w_value, 0x0400);
    assert_eq!(setup.w_index, 0x0e00);
    assert_eq!(setup.w_length, 2);
    assert_eq!(HeadphoneSource0204::Main.payload(), [0x01, 0x01]);
    assert_eq!(HeadphoneSource0204::Aux.payload(), [0x01, 0x02]);
}

#[test]
fn candidate_read_uses_the_discovered_unit_and_interface() {
    let setup = ControlSetup::get_0204_headphone_source(23, 2);
    assert_eq!(setup.bm_request_type, 0xa1);
    assert_eq!(setup.b_request, 0x81);
    assert_eq!(setup.w_value, 0x0400);
    assert_eq!(setup.w_index, 0x1702);
    assert_eq!(setup.w_length, 2);
}

#[test]
fn unknown_or_partial_headphone_replies_are_not_guessed() {
    assert_eq!(
        HeadphoneSource0204::from_payload(&[1, 1]),
        Some(HeadphoneSource0204::Main)
    );
    assert_eq!(
        HeadphoneSource0204::from_payload(&[1, 2]),
        Some(HeadphoneSource0204::Aux)
    );
    for bytes in [
        &[][..],
        &[1][..],
        &[0, 1][..],
        &[1, 0][..],
        &[1, 3][..],
        &[1, 1, 0][..],
    ] {
        assert_eq!(HeadphoneSource0204::from_payload(bytes), None);
        assert_eq!(
            unsafe { emu_0204_headphone_source_decode(bytes.as_ptr(), bytes.len() as u32) },
            -2
        );
    }
    assert_eq!(
        unsafe { emu_0204_headphone_source_decode([1, 1].as_ptr(), 2) },
        0
    );
    assert_eq!(
        unsafe { emu_0204_headphone_source_decode([1, 2].as_ptr(), 2) },
        1
    );
    assert_eq!(
        unsafe { emu_0204_headphone_source_decode(core::ptr::null(), 2) },
        -1
    );
}

#[test]
fn auxiliary_headphones_require_a_known_rate_up_to_96k() {
    for rate in RateCode::ALL {
        assert!(HeadphoneSource0204::Main.supports_rate(rate.hz()));
        assert_eq!(
            HeadphoneSource0204::Aux.supports_rate(rate.hz()),
            rate.hz() <= 96000
        );
        for source in [HeadphoneSource0204::Main, HeadphoneSource0204::Aux] {
            let mut bytes = [0xcc, 0xdd];
            let result = unsafe {
                emu_0204_headphone_source_encode(source as u8, rate.hz(), bytes.as_mut_ptr())
            };
            if source.supports_rate(rate.hz()) {
                assert_eq!(result, 0);
                assert_eq!(bytes, source.payload());
            } else {
                assert_eq!(result, -2);
                assert_eq!(bytes, [0xcc, 0xdd]);
            }
        }
    }
    for (source, hz) in [(2, 48000), (0, 0), (1, 32000), (0, 100000)] {
        let mut bytes = [0xcc, 0xdd];
        assert_eq!(
            unsafe { emu_0204_headphone_source_encode(source, hz, bytes.as_mut_ptr()) },
            -2
        );
        assert_eq!(bytes, [0xcc, 0xdd]);
    }
    assert_eq!(
        unsafe { emu_0204_headphone_source_encode(0, 48000, core::ptr::null_mut()) },
        -1
    );
}

#[test]
fn headphone_setup_ffi_checks_output_pointers() {
    let mut setup = ControlSetup::get_xu(0, 0, 0, 0);
    unsafe {
        assert_eq!(emu_setup_get_0204_headphone_source(14, 0, &mut setup), 0);
        assert_eq!(setup, ControlSetup::get_0204_headphone_source(14, 0));
        assert_eq!(emu_setup_set_0204_headphone_source(14, 0, &mut setup), 0);
        assert_eq!(setup, ControlSetup::set_0204_headphone_source(14, 0));
        assert_eq!(
            emu_setup_get_0204_headphone_source(14, 0, core::ptr::null_mut()),
            -1
        );
        assert_eq!(
            emu_setup_set_0204_headphone_source(14, 0, core::ptr::null_mut()),
            -1
        );
    }
}
