use iced::{Element, Size, widget::{button, column, row, text}};

// 三个真实的 Iced 按钮。只有框架完成按下、抬起和命中判断，才会产生业务消息。
#[derive(Debug, Clone, Copy)]
enum Msg { Add, Details, Logs }

fn update(count: &mut u32, msg: Msg) {
    *count += 1;
    println!("clicked {msg:?} {count}");
}

fn view(count: &u32) -> Element<'_, Msg> {
    let controls = row![
        button("Add client").width(180).height(70).on_press(Msg::Add),
        button("Details").width(180).height(70).on_press(Msg::Details),
        button("Logs").width(180).height(70).on_press(Msg::Logs),
    ].spacing(10);
    column![controls, text(format!("Count: {count}"))].padding(20).spacing(10).into()
}

fn main() -> iced::Result {
    // 由测试脚本在远离本地鼠标的位置非激活显示，保留原生窗口边框和标题栏。
    iced::application(u32::default, update, view)
        .title("TailRemote Iced Regression")
        .window(iced::window::Settings {
            size: Size::new(640., 360.), visible: false, ..Default::default()
        })
        .run()
}
