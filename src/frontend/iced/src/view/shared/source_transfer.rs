use super::controls;
use crate::fluent_theme::Element;
use crate::generated::{SOURCE_TRANSFER_VALUES, SourceTransfer, WorkflowSettingsField};

fn label(transfer: SourceTransfer) -> &'static str {
    match transfer {
        SourceTransfer::Auto => "Automatic",
        SourceTransfer::DmaRequired => "Require DMA",
        SourceTransfer::H2d => "Host to device",
        SourceTransfer::GdrCopy => "GDRCopy",
    }
}

pub(crate) fn choices<'a, Message: 'a>(
    selection: &WorkflowSettingsField<SourceTransfer>,
    cell: impl Fn(String, &'static str, bool, SourceTransfer) -> Element<'a, Message>,
) -> Element<'a, Message> {
    let mut grid = controls::grid(116.0, 2);
    for &transfer in SOURCE_TRANSFER_VALUES {
        grid = grid.push(cell(
            format!("{}.{transfer:?}", selection.constraint.stable_field_id),
            label(transfer),
            selection.value == transfer,
            transfer,
        ));
    }
    grid.into()
}
