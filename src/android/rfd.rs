//! Android has no native file dialog egui can open, so the choosers act as
//! if the listener cancelled them: the same path a dismissed dialog takes on
//! the desktop. Mirrors the slice of `rfd`'s API `backend.rs` uses.

use std::future::Future;
use std::path::Path;

pub struct FileHandle(std::path::PathBuf);

impl FileHandle {
    pub fn path(&self) -> &Path {
        &self.0
    }
}

#[derive(Default)]
pub struct AsyncFileDialog;

impl AsyncFileDialog {
    pub fn new() -> Self {
        Self
    }

    pub fn set_title(self, _title: &str) -> Self {
        self
    }

    pub fn add_filter(self, _name: &str, _extensions: &[&str]) -> Self {
        self
    }

    pub fn pick_file(self) -> impl Future<Output = Option<FileHandle>> + Send {
        std::future::ready(None)
    }

    pub fn pick_folder(self) -> impl Future<Output = Option<FileHandle>> + Send {
        std::future::ready(None)
    }
}
