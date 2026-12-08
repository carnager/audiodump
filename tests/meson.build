fixtures = meson.current_source_dir() / 'fixtures'
python = find_program('python3')

unit = executable('unit', 'unit.c',
    include_directories: inc,
    link_with: core,
    dependencies: deps,
)
test('unit', unit,
    args: [fixtures, meson.current_build_dir() / 'unit-scratch'],
    timeout: 120)

test('faults', python,
    args: [files('faults.py'), audiodump, fixtures],
    timeout: 600)

test('api', python,
    args: [files('api.py'), audiodump, fixtures],
    timeout: 600)

cyanrip = get_option('cyanrip')
if cyanrip != ''
    test('compare_cyanrip', python,
        args: [files('compare_cyanrip.py'), audiodump, cyanrip, fixtures],
        timeout: 1200)
endif
