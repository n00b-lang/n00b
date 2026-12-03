;; -*- lexical-binding: t; -*-

(require 'n00b-mode)

(defun n00b-format-buffer ()
  (interactive)
  (let* ((source (current-buffer))
         (dir (make-temp-file "n00b-fmt" t))
         (input (expand-file-name "buffer.n" dir))
         (output (expand-file-name "formatted.n" dir))
         (errors (get-buffer-create "*n00b-fmt*")))
    (unwind-protect
        (progn
          (n00b-mode--write-buffer input)
          (with-current-buffer errors
            (let ((inhibit-read-only t))
              (erase-buffer)))
          (if (not (zerop (call-process n00b-program nil errors nil
                                        "fmt" "-o" output input)))
              (message "n00b fmt failed; see %s" (buffer-name errors))
            (with-temp-buffer
              (let ((coding-system-for-read 'utf-8-unix))
                (insert-file-contents output))
              (let ((formatted (current-buffer)))
                (with-current-buffer source
                  (save-restriction
                    (widen)
                    (unless (zerop (compare-buffer-substrings
                                    source nil nil formatted nil nil))
                      (replace-buffer-contents formatted))))))))
      (delete-directory dir t))))

(defun n00b-format-before-save ()
  (when (executable-find n00b-program)
    (condition-case err
        (n00b-format-buffer)
      (error (message "n00b fmt: %s" (error-message-string err))))))

(provide 'n00b-format)
